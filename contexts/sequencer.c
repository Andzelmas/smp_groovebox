#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
// my libraries
#include "sequencer.h"
#include "../types.h"
#include "../util_funcs/ring_buffer.h"
#include "../util_funcs/string_funcs.h"

#define SEQ_NAME_MAX 32
#define SEQ_TRACK_WORD "Track"
#define SEQ_CLIP_WORD "Clip"
#define SEQ_STORE_START 8
// launch / stop requests a track's queue holds
#define SEQ_REQ_QUEUE 16
// how long a halt waits for the processes
#define SEQ_HALT_WAIT_MS 1000
// reads of a play snapshot torn by the process's writes before the last
// whole one is kept
#define SEQ_PLAY_TRIES 64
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
    SEQ_CLIP_PARAM_LOOP,
    SEQ_CLIP_PARAM_COUNT
};

// a beat of each is a whole number of ticks
static const uint32_t meter_dens[SEQ_METER_DENS] = {2, 4, 8, 16};

typedef enum {
    SEQ_REQ_NONE = 0,
    SEQ_REQ_LAUNCH,
    SEQ_REQ_STOP,
} SeqReqKind;

typedef struct {
    SeqReqKind kind;
    uint32_t clip_uid; // LAUNCH
} SEQ_REQ;

// the notes that sound inside a clip, cut at its end, in the clip's order.
// Shared by the clip and the plans listing it, never changed once published
typedef struct {
    unsigned int refs; // [main-thread] holders, freed at 0
    uint32_t ticks;
    // false: a one-shot
    bool loop;
    size_t count;
    SEQ_EVENT events[];
} SEQ_COMPILED;

typedef struct {
    uint32_t uid;
    SEQ_COMPILED *compiled;
} SEQ_PLAN_CLIP;

// what a track's process reads: the track's clips in order. Never changed
// once published
typedef struct _seq_plan SEQ_PLAN;
struct _seq_plan {
    unsigned int gen;
    // [main-thread], once replaced: freed when the ack reaches free_at
    unsigned int free_at;
    SEQ_PLAN *retired_next;
    size_t count;
    SEQ_PLAN_CLIP clips[];
};

// what a track's process last published
typedef struct {
    // the playing clip, 0 = none, and its tick
    uint32_t clip_uid;
    uint32_t tick;
    // reqs_taken as of the last cycle that ended with no request waiting
    unsigned int done;
} SEQ_PLAY;

// a sounding note, by its pitch. Ticks count from the track's anchor
typedef struct {
    bool on;
    uint8_t channel;
    // its event in the playing clip
    uint32_t id;
    uint32_t start;
    int64_t from;
    int64_t off;
} SEQ_NOTE;

// a track's side its process reads, the node's user_data. The graph releases
// it once no plan runs the node, so it outlives the track - the params too
typedef struct {
    // the newest plan and the gen the process last loaded
    _Atomic(SEQ_PLAN *) plan;
    atomic_uint ack;
    // [main-thread] -> [audio-thread]
    RING_BUFFER *reqs;
    // set before the node runs, never changed. params: the track's
    TRANSPORT *transport;
    GRAPH_PORT *port;
    PRM_CONTAIN *params;
    // val_ids by seqTrackParamId
    int val[SEQ_TRACK_PARAM_COUNT];
    // [main-thread] -> [audio-thread]: end the notes, send nothing more;
    // [audio-thread] -> [main-thread]: done
    atomic_bool halt;
    atomic_bool halted;
    // [audio-thread] -> [main-thread]: reqs_taken as of the last cycle that
    // ended with nothing playing, queued or sounding
    atomic_uint idle_at;
    // [audio-thread] -> [main-thread]: a SEQ_PLAY each cycle, a seqlock -
    // play_seq is odd while the process writes the fields. All seq_cst, so
    // main's field loads stay between its two play_seq loads
    atomic_uint play_seq;
    atomic_uint play_clip;
    atomic_uint play_tick;
    atomic_uint play_done;
    // [main-thread]
    unsigned int plan_gen;
    SEQ_PLAN *retired;
    unsigned int reqs_sent;
    // the newest request sent, the last whole SEQ_PLAY read
    SEQ_REQ req_last;
    SEQ_PLAY play;
    // [audio-thread] the newest request not acted on yet; how many were read
    SEQ_REQ queued;
    unsigned int reqs_taken;
    // the playing clip, 0 = none, the beat of its tick 0 and the tick the
    // last cycle reached. Its Loop as last seen; a one-shot plays its pass:
    // the ticks from pass * its length
    uint32_t clip_uid;
    double anchor;
    uint32_t tick;
    bool clip_loop;
    int64_t pass;
    // the plan the sounding notes were last checked against
    unsigned int plan_seen;
    // the last cycle: rolled, its grid_to and beat_type
    bool rolling;
    double grid_to;
    double beat_type;
    SEQ_NOTE notes[SEQ_NOTE_MAX + 1];
    unsigned int sounding;
    // notes a full out kept from ending at a switch or a one-shot's end:
    // they end at the next cycle's first frame
    bool end_pending;
} SEQ_TRACK_RT;

static bool track_process_rt(void *arg, NFRAMES_T nframes);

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
    // a rename gave the name, it is not word_N
    bool named;
    PRM_CONTAIN *params;
} SEQ_ITEM;

typedef struct _seq_track {
    SEQ_ITEM item;
    GRAPH_NODE *node;
    SEQ_TRACK_RT *rt;
    // a clip was compiled or removed since the last plan
    bool plan_stale;
    // a halt waits for its process
    bool halting;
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
    // the newest compile, NULL before the first, and the events_generation
    // it was made from
    SEQ_COMPILED *compiled;
    uint32_t compiled_from;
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
    TRANSPORT *transport;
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

static void item_name_default(SEQ_ITEM *item, const char *word) {
    snprintf(item->name, sizeof(item->name), "%s_%u", word, item->num);
    item->named = false;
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
    item_name_default(item, word);
}

// in place, so a borrowed name stays valid. "" gives back word_N
static int item_rename(SEQ_ITEM *item, const char *name, const char *word) {
    if (!name)
        return -1;
    if (name[0] == '\0') {
        item_name_default(item, word);
        return 0;
    }
    if (!str_name_valid(name, sizeof(item->name) - 1))
        return -1;
    snprintf(item->name, sizeof(item->name), "%s", name);
    item->named = true;
    return 0;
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
    const SEQ_TRACK_RT *rt = (const SEQ_TRACK_RT *)user_data;
    if (!rt || !ret_string || string_len == 0)
        return 0;
    static const char *const mute_names[] = {"Off", "On"};
    static const char *const quant_names[] = {"Bar", "Beat", "Off"};
    int written = 0;
    if (val_id == rt->val[SEQ_TRACK_PARAM_MUTE] && value >= 0 && value <= 1)
        written =
            snprintf(ret_string, string_len, "%s", mute_names[(int)value]);
    else if (val_id == rt->val[SEQ_TRACK_PARAM_QUANT] &&
             value >= SEQ_QUANT_BAR && value <= SEQ_QUANT_OFF)
        written =
            snprintf(ret_string, string_len, "%s", quant_names[(int)value]);
    else
        written = snprintf(ret_string, string_len, "%g", value);
    return written > 0 ? 1 : 0;
}

// into the rt side, which frees them
static int track_params_init(SEQ_TRACK *track) {
    SEQ_TRACK_RT *rt = track->rt;
    PRM_CONT_USER_DATA user_data = {.user_data = rt,
                                    .val_to_string = track_val_to_string};
    PRM_CONTAIN *params = params_init_param_container(&user_data);
    rt->params = params;
    track->item.params = params;
    if (!params)
        return -1;
    rt->val[SEQ_TRACK_PARAM_CHANNEL] =
        param_add_param(params, "Channel", "channel", 1, 1, SEQ_MIDI_CHANNELS,
                        1, 0, SEQ_TRACK_PARAM_CHANNEL, 0, 0, NULL);
    rt->val[SEQ_TRACK_PARAM_MUTE] =
        param_add_param(params, "Mute", "mute", 0, 0, 1, 1, 0,
                        SEQ_TRACK_PARAM_MUTE, PARAM_FLAG_ENUM, 0, NULL);
    rt->val[SEQ_TRACK_PARAM_QUANT] = param_add_param(
        params, "Quant", "quant", SEQ_QUANT_BAR, SEQ_QUANT_BAR, SEQ_QUANT_OFF,
        1, 0, SEQ_TRACK_PARAM_QUANT, PARAM_FLAG_ENUM, 0, NULL);
    for (int i = SEQ_TRACK_PARAM_NONE + 1; i < SEQ_TRACK_PARAM_COUNT; i++)
        if (rt->val[i] < 0)
            return -1;
    return 0;
}

// Meter_Den by the den, Loop by name, the rest plain numbers
static unsigned int clip_val_to_string(const void *user_data, int val_id,
                                       PARAM_T value, char *ret_string,
                                       uint32_t string_len) {
    const SEQ_CLIP *clip = (const SEQ_CLIP *)user_data;
    if (!clip || !ret_string || string_len == 0)
        return 0;
    static const char *const loop_names[] = {"Off", "On"};
    int written = 0;
    if (val_id == clip->val[SEQ_CLIP_PARAM_METER_DEN] && value >= 0 &&
        value < SEQ_METER_DENS)
        written = snprintf(ret_string, string_len, "%u",
                           (unsigned int)meter_dens[(int)value]);
    else if (val_id == clip->val[SEQ_CLIP_PARAM_LOOP] && value >= 0 &&
             value <= 1)
        written =
            snprintf(ret_string, string_len, "%s", loop_names[(int)value]);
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
    clip->val[SEQ_CLIP_PARAM_LOOP] =
        param_add_param(params, "Loop", "loop", 1, 0, 1, 1, 0,
                        SEQ_CLIP_PARAM_LOOP, PARAM_FLAG_ENUM, 0, NULL);
    for (int i = SEQ_CLIP_PARAM_NONE + 1; i < SEQ_CLIP_PARAM_COUNT; i++)
        if (clip->val[i] < 0)
            return -1;
    return 0;
}

static uint32_t clip_param(const SEQ_CLIP *clip, int which) {
    return (uint32_t)param_get_value(clip->item.params, clip->val[which], 0);
}

// the params keep every value in range
static uint32_t clip_beat(const SEQ_CLIP *clip) {
    return SEQ_TICKS_WHOLE /
           meter_dens[clip_param(clip, SEQ_CLIP_PARAM_METER_DEN)];
}

static uint32_t clip_bar(const SEQ_CLIP *clip) {
    return clip_param(clip, SEQ_CLIP_PARAM_METER_NUM) * clip_beat(clip);
}

static uint32_t clip_ticks(const SEQ_CLIP *clip) {
    return clip_param(clip, SEQ_CLIP_PARAM_LENGTH) * clip_bar(clip);
}

static void compiled_release(SEQ_COMPILED *compiled) {
    if (compiled && --compiled->refs == 0)
        free(compiled);
}

static void track_plan_free(SEQ_PLAN *plan) {
    if (!plan)
        return;
    for (size_t i = 0; i < plan->count; i++)
        compiled_release(plan->clips[i].compiled);
    free(plan);
}

// the clip's compiled notes in plan, NULL when the plan lacks the clip
static const SEQ_COMPILED *track_plan_find(const SEQ_PLAN *plan,
                                           uint32_t uid) {
    for (size_t i = 0; plan && i < plan->count; i++)
        if (plan->clips[i].uid == uid)
            return plan->clips[i].compiled;
    return NULL;
}

static SEQ_TRACK_RT *track_rt_new(TRANSPORT *transport) {
    SEQ_TRACK_RT *rt = (SEQ_TRACK_RT *)calloc(1, sizeof(SEQ_TRACK_RT));
    if (!rt)
        return NULL;
    atomic_init(&rt->plan, NULL);
    atomic_init(&rt->ack, 0U);
    atomic_init(&rt->halt, false);
    atomic_init(&rt->halted, false);
    atomic_init(&rt->idle_at, 0U);
    atomic_init(&rt->play_seq, 0U);
    atomic_init(&rt->play_clip, 0U);
    atomic_init(&rt->play_tick, 0U);
    atomic_init(&rt->play_done, 0U);
    rt->transport = transport;
    rt->reqs = ring_buffer_init(sizeof(SEQ_REQ), SEQ_REQ_QUEUE);
    if (!rt->reqs) {
        free(rt);
        return NULL;
    }
    return rt;
}

// GRAPH_RELEASE_FN: no process runs with it any more
static void track_rt_release(void *arg) {
    SEQ_TRACK_RT *rt = (SEQ_TRACK_RT *)arg;
    if (!rt)
        return;
    track_plan_free(atomic_load(&rt->plan));
    while (rt->retired) {
        SEQ_PLAN *next = rt->retired->retired_next;
        track_plan_free(rt->retired);
        rt->retired = next;
    }
    ring_buffer_clean(rt->reqs);
    param_clean_param_container(rt->params);
    free(rt);
}

// free the plans the process can not be reading
static void track_rt_reclaim(SEQ_TRACK_RT *rt) {
    unsigned int ack = atomic_load(&rt->ack);
    for (SEQ_PLAN **p = &rt->retired; *p;) {
        SEQ_PLAN *plan = *p;
        if (plan->free_at > ack) {
            p = &plan->retired_next;
            continue;
        }
        *p = plan->retired_next;
        track_plan_free(plan);
    }
}

static void track_free(SEQUENCER *seq, SEQ_TRACK *track) {
    if (track->node)
        graph_node_remove(seq->graph, track->node, track_rt_release);
    else
        track_rt_release(track->rt);
    free(track);
}

static void clip_free(SEQ_CLIP *clip) {
    param_clean_param_container(clip->item.params);
    compiled_release(clip->compiled);
    free(clip->events);
    free(clip);
}

static SEQ_TRACK *clip_track(SEQUENCER *seq, const SEQ_CLIP *clip) {
    return track_get(seq, store_find_uid(&seq->tracks, clip->item.parent_uid));
}

SEQUENCER *seq_init(GRAPH *graph, TRANSPORT *transport, uint64_t track_tag) {
    if (!graph || !transport || track_tag == 0)
        return NULL;
    SEQUENCER *seq = (SEQUENCER *)calloc(1, sizeof(SEQUENCER));
    if (!seq)
        return NULL;
    seq->graph = graph;
    seq->transport = transport;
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

// asks the track's process to end its notes and send nothing more. Whether to
// wait for it: not once it acked, nor when it read every request and since
// ended a cycle idle - with no request it stays so
static bool track_halt(SEQ_TRACK *track) {
    SEQ_TRACK_RT *rt = track->rt;
    atomic_store(&rt->halt, true);
    return !atomic_load(&rt->halted) &&
           atomic_load(&rt->idle_at) != rt->reqs_sent;
}

// the graph may not run any more - never waits for good
void seq_halt(SEQUENCER *seq) {
    if (!seq)
        return;
    unsigned int count = seq->tracks.count;
    bool wait = false;
    for (unsigned int i = 0; i < count; i++) {
        SEQ_TRACK *track = (SEQ_TRACK *)store_ordered(&seq->tracks, i);
        track->halting = track_halt(track);
        wait = wait || track->halting;
    }
    const struct timespec ms = {.tv_sec = 0, .tv_nsec = 1000000};
    for (int t = 0; wait && t < SEQ_HALT_WAIT_MS; t++) {
        nanosleep(&ms, NULL);
        wait = false;
        for (unsigned int i = 0; i < count; i++) {
            SEQ_TRACK *track = (SEQ_TRACK *)store_ordered(&seq->tracks, i);
            if (track->halting && !atomic_load(&track->rt->halted))
                wait = true;
        }
    }
}

uint32_t seq_track_add(SEQUENCER *seq, uint32_t num) {
    if (!seq)
        return 0;
    SEQ_TRACK *track = (SEQ_TRACK *)calloc(1, sizeof(SEQ_TRACK));
    if (!track)
        return 0;
    item_init(&track->item, seq, &seq->tracks, 0, ++next_track_uid, num,
              SEQ_TRACK_WORD);
    track->rt = track_rt_new(seq->transport);
    if (track->rt && track_params_init(track) == 0)
        track->node = graph_node_add(seq->graph, seq->track_tag,
                                     track->item.uid, GRAPH_NODE_PLAIN,
                                     track_process_rt, track->rt);
    // no plan runs the node yet
    if (track->node)
        track->rt->port =
            graph_port_create(seq->graph, track->node, PORT_TYPE_MIDI,
                              PORT_FLOW_OUTPUT, SEQ_TRACK_PORT_NAME);
    if (track->node && track->rt->port)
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

int seq_track_rename(SEQUENCER *seq, int track_id, const char *name) {
    SEQ_TRACK *track = track_get(seq, track_id);
    return track ? item_rename(&track->item, name, SEQ_TRACK_WORD) : -1;
}

bool seq_track_named(SEQUENCER *seq, int track_id) {
    SEQ_TRACK *track = track_get(seq, track_id);
    return track && track->item.named;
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
              num, SEQ_CLIP_WORD);
    if (clip_params_init(clip) == 0)
        clip->item.self_id = store_push(&seq->clips, &clip->item);
    if (clip->item.self_id < 0) {
        clip_free(clip);
        return 0;
    }
    seq->generation++;
    return clip->item.uid;
}

uint32_t seq_clip_duplicate(SEQUENCER *seq, int clip_id) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    if (!clip)
        return 0;
    size_t n = clip->event_count;
    if (n > UINT32_MAX - next_event_id)
        return 0;
    SEQ_EVENT *events = NULL;
    if (n > 0) {
        events = malloc(sizeof(SEQ_EVENT) * n);
        if (!events)
            return 0;
        memcpy(events, clip->events, sizeof(SEQ_EVENT) * n);
    }
    uint32_t uid = seq_clip_add(
        seq, store_find_uid(&seq->tracks, clip->item.parent_uid), 0);
    SEQ_CLIP *copy = clip_get(seq, seq_clip_find_uid(seq, uid));
    if (!copy) {
        free(events);
        return 0;
    }
    if (clip->item.named)
        item_rename(&copy->item, clip->item.name, SEQ_CLIP_WORD);
    for (int i = SEQ_CLIP_PARAM_NONE + 1; i < SEQ_CLIP_PARAM_COUNT; i++)
        param_set_value(copy->item.params, copy->val[i],
                        param_get_value(clip->item.params, clip->val[i], 0),
                        NULL, Operation_SetValue);
    // new ids in the old order keep it sorted
    for (size_t i = 0; i < n; i++)
        events[i].id = ++next_event_id;
    copy->events = events;
    copy->event_count = n;
    copy->event_span = clip->event_span;
    if (n > 0)
        copy->events_generation++;
    return uid;
}

int seq_clip_remove(SEQUENCER *seq, int clip_id) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    if (!clip)
        return -1;
    clip_track(seq, clip)->plan_stale = true;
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

int seq_clip_rename(SEQUENCER *seq, int clip_id, const char *name) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    return clip ? item_rename(&clip->item, name, SEQ_CLIP_WORD) : -1;
}

bool seq_clip_named(SEQUENCER *seq, int clip_id) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    return clip && clip->item.named;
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

bool seq_clip_meter(SEQUENCER *seq, int clip_id, uint32_t *out_bar,
                    uint32_t *out_beat) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    if (!clip || !out_bar || !out_beat)
        return false;
    *out_bar = clip_bar(clip);
    *out_beat = clip_beat(clip);
    return true;
}

// the process's last SEQ_PLAY. A read its writes tore is tried again, then
// the last whole one stays
static SEQ_PLAY track_play(SEQ_TRACK_RT *rt) {
    for (int i = 0; i < SEQ_PLAY_TRIES; i++) {
        unsigned int seq = atomic_load(&rt->play_seq);
        if (seq & 1)
            continue;
        SEQ_PLAY play = {.clip_uid = atomic_load(&rt->play_clip),
                         .tick = atomic_load(&rt->play_tick),
                         .done = atomic_load(&rt->play_done)};
        if (atomic_load(&rt->play_seq) == seq) {
            rt->play = play;
            break;
        }
    }
    return rt->play;
}

uint32_t seq_clip_play_state(SEQUENCER *seq, int clip_id, uint32_t *out_tick) {
    if (out_tick)
        *out_tick = 0;
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    if (!clip)
        return 0;
    SEQ_TRACK_RT *rt = clip_track(seq, clip)->rt;
    SEQ_PLAY play = track_play(rt);
    // the newest request waits: the process has not read it or not acted on
    // it yet
    bool waits = play.done != rt->reqs_sent;
    uint32_t uid = clip->item.uid;
    uint32_t flags = 0;
    if (play.clip_uid == uid) {
        flags |= SEQ_CLIP_PLAYING;
        if (out_tick)
            *out_tick = play.tick;
        if (waits && rt->req_last.kind == SEQ_REQ_STOP)
            flags |= SEQ_CLIP_STOPPING;
    }
    if (waits && rt->req_last.kind == SEQ_REQ_LAUNCH &&
        rt->req_last.clip_uid == uid)
        flags |= SEQ_CLIP_QUEUED;
    return flags;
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
           a->kind == b->kind && a->number == b->number &&
           a->value == b->value && a->lane == b->lane;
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

// pitch, velocity and lane into range, start and length into the clip unless
// they are was's. A start past the end (a kept event's) leaves 1 tick of room
static void note_clamp(SEQ_EVENT *ev, const SEQ_EVENT *was, uint32_t ticks) {
    if (ev->number > SEQ_NOTE_MAX)
        ev->number = SEQ_NOTE_MAX;
    if (ev->lane >= SEQ_LANES)
        ev->lane = SEQ_LANES - 1;
    if (ev->value < 1)
        ev->value = 1;
    else if (ev->value > SEQ_NOTE_MAX)
        ev->value = SEQ_NOTE_MAX;
    if ((!was || ev->start != was->start) && ev->start >= ticks)
        ev->start = ticks - 1;
    if (was && ev->length == was->length) {
        // a kept length still ends within 32 bits
        if (ev->length > UINT32_MAX - ev->start)
            ev->length = UINT32_MAX - ev->start;
        return;
    }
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

typedef void (*SEQ_NOTE_FN)(SEQ_EVENT *note, const void *arg);

// fn changes each NOTE of the clip, all go as one batch. Unclamped, so a
// note past the end stays there
static SeqEventsResult notes_change(SEQUENCER *seq, int clip_id,
                                    SEQ_NOTE_FN fn, const void *arg) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    if (!clip)
        return SEQ_EVENTS_ERR_INVALID;
    size_t count = 0;
    for (size_t i = 0; i < clip->event_count; i++)
        count += clip->events[i].kind == SEQ_EVENT_NOTE;
    if (count == 0)
        return SEQ_EVENTS_OK;
    SEQ_EDIT *edits = malloc(sizeof(SEQ_EDIT) * count);
    if (!edits)
        return SEQ_EVENTS_ERR_ALLOC;
    size_t n = 0;
    for (size_t i = 0; i < clip->event_count; i++) {
        if (clip->events[i].kind != SEQ_EVENT_NOTE)
            continue;
        edits[n] = (SEQ_EDIT){.op = SEQ_EDIT_SET, .event = clip->events[i]};
        fn(&edits[n].event, arg);
        n++;
    }
    SeqEventsResult res = seq_events_edit(seq, clip_id, edits, count, false);
    free(edits);
    return res;
}

typedef struct {
    uint32_t grid;
    uint32_t ticks;
} SEQ_QUANTIZE;

static void note_quantize(SEQ_EVENT *note, const void *arg) {
    const SEQ_QUANTIZE *q = (const SEQ_QUANTIZE *)arg;
    uint64_t at = ((uint64_t)note->start + q->grid / 2) / q->grid * q->grid;
    // start + length stays within 32 bits
    if (at + note->length > UINT32_MAX)
        at = note->start / q->grid * q->grid;
    // the clip's end is a step, the next pass's 0
    if (note->start < q->ticks && at >= q->ticks)
        at = 0;
    note->start = (uint32_t)at;
}

SeqEventsResult seq_events_quantize(SEQUENCER *seq, int clip_id,
                                    uint32_t steps) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    if (!clip || steps == 0 || clip_beat(clip) % steps != 0)
        return SEQ_EVENTS_ERR_INVALID;
    SEQ_QUANTIZE q = {.grid = clip_beat(clip) / steps,
                      .ticks = clip_ticks(clip)};
    return notes_change(seq, clip_id, note_quantize, &q);
}

static void note_transpose(SEQ_EVENT *note, const void *arg) {
    note->number = (uint16_t)(note->number + *(const int32_t *)arg);
}

SeqEventsResult seq_events_transpose(SEQUENCER *seq, int clip_id,
                                     int32_t semitones) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    if (!clip)
        return SEQ_EVENTS_ERR_INVALID;
    int32_t low = SEQ_NOTE_MAX;
    int32_t high = 0;
    for (size_t i = 0; i < clip->event_count; i++) {
        const SEQ_EVENT *ev = &clip->events[i];
        if (ev->kind != SEQ_EVENT_NOTE)
            continue;
        if (ev->number < low)
            low = ev->number;
        if (ev->number > high)
            high = ev->number;
    }
    if (semitones > SEQ_NOTE_MAX - high)
        semitones = SEQ_NOTE_MAX - high;
    if (semitones < -low)
        semitones = -low;
    if (semitones == 0)
        return SEQ_EVENTS_OK;
    return notes_change(seq, clip_id, note_transpose, &semitones);
}

// the edit keeps it in 1-127, the top here keeps lround in range
static void note_velocity_scale(SEQ_EVENT *note, const void *arg) {
    double value = note->value * *(const double *)arg / 100.0;
    note->value = value >= SEQ_NOTE_MAX ? SEQ_NOTE_MAX : (int32_t)lround(value);
}

SeqEventsResult seq_events_velocity_scale(SEQUENCER *seq, int clip_id,
                                          double percent) {
    if (!(percent >= 0) || isinf(percent))
        return SEQ_EVENTS_ERR_INVALID;
    return notes_change(seq, clip_id, note_velocity_scale, &percent);
}

SeqEventsResult seq_events_clear(SEQUENCER *seq, int clip_id) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    if (!clip)
        return SEQ_EVENTS_ERR_INVALID;
    if (clip->event_count == 0)
        return SEQ_EVENTS_OK;
    free(clip->events);
    clip->events = NULL;
    clip->event_count = 0;
    clip->event_span = 0;
    clip->events_generation++;
    return SEQ_EVENTS_OK;
}

// the notes that sound inside the clip as it is now. NULL on failure
static SEQ_COMPILED *clip_compile(const SEQ_CLIP *clip) {
    uint32_t ticks = clip_ticks(clip);
    size_t count = events_first_at(clip->events, clip->event_count, ticks);
    SEQ_COMPILED *compiled =
        malloc(sizeof(SEQ_COMPILED) + sizeof(SEQ_EVENT) * count);
    if (!compiled)
        return NULL;
    compiled->refs = 1;
    compiled->ticks = ticks;
    compiled->loop = clip_param(clip, SEQ_CLIP_PARAM_LOOP) != 0;
    compiled->count = count;
    for (size_t i = 0; i < count; i++) {
        SEQ_EVENT ev = clip->events[i];
        if (ev.length > ticks - ev.start)
            ev.length = ticks - ev.start;
        compiled->events[i] = ev;
    }
    return compiled;
}

static bool clip_stale(const SEQ_CLIP *clip) {
    return !clip->compiled || clip->compiled_from != clip->events_generation ||
           clip->compiled->ticks != clip_ticks(clip) ||
           clip->compiled->loop != (clip_param(clip, SEQ_CLIP_PARAM_LOOP) != 0);
}

// [audio-thread] from here to track_process_rt

// one cycle of a track: where, into what, on which channel
typedef struct {
    const TRANSPORT_POS *pos;
    MIDI_BUF *out;
    // ticks per transport beat
    double tick_rate;
    uint8_t channel;
} SEQ_CYCLE;

static double tick_beat(const SEQ_TRACK_RT *rt, const SEQ_CYCLE *c,
                        int64_t tick) {
    return rt->anchor + (double)tick / c->tick_rate;
}

// the first tick whose beat is after beat, decided by the beats as the grid
// range is - the estimate may round either way
static int64_t tick_after(const SEQ_TRACK_RT *rt, const SEQ_CYCLE *c,
                          double beat) {
    int64_t tick = (int64_t)floor((beat - rt->anchor) * c->tick_rate) + 1;
    while (tick_beat(rt, c, tick - 1) > beat)
        tick--;
    while (tick_beat(rt, c, tick) <= beat)
        tick++;
    return tick;
}

static NFRAMES_T tick_offset(const SEQ_TRACK_RT *rt, const SEQ_CYCLE *c,
                             int64_t tick) {
    return transport_offset_at(c->pos, tick_beat(rt, c, tick));
}

// false when out is full: it still sounds, a later call tries again
static bool note_off_rt(SEQ_TRACK_RT *rt, MIDI_BUF *out, int pitch,
                        NFRAMES_T offset) {
    SEQ_NOTE *note = &rt->notes[pitch];
    uint8_t msg[3] = {(uint8_t)(MIDI_NOTE_OFF | note->channel), (uint8_t)pitch,
                      MIDI_RELEASE_VELOCITY_DEFAULT};
    if (!midi_buf_push(out, offset, msg, 3))
        return false;
    note->on = false;
    rt->sounding--;
    return true;
}

// false when some still sound
static bool notes_end_rt(SEQ_TRACK_RT *rt, MIDI_BUF *out, NFRAMES_T offset) {
    for (int p = 0; rt->sounding > 0 && p <= SEQ_NOTE_MAX; p++)
        if (rt->notes[p].on && !note_off_rt(rt, out, p, offset))
            return false;
    return true;
}

// the notes that end by tick, in order
static void notes_off_until_rt(SEQ_TRACK_RT *rt, const SEQ_CYCLE *c,
                               int64_t tick) {
    while (rt->sounding > 0) {
        int first = -1;
        for (int p = 0; p <= SEQ_NOTE_MAX; p++) {
            const SEQ_NOTE *note = &rt->notes[p];
            if (note->on && note->off <= tick &&
                (first < 0 || note->off < rt->notes[first].off))
                first = p;
        }
        if (first < 0 ||
            !note_off_rt(rt, c->out, first,
                         tick_offset(rt, c, rt->notes[first].off)))
            return;
    }
}

static void note_on_rt(SEQ_TRACK_RT *rt, const SEQ_CYCLE *c,
                       const SEQ_EVENT *ev, int64_t tick) {
    NFRAMES_T offset = tick_offset(rt, c, tick);
    SEQ_NOTE *note = &rt->notes[ev->number];
    // a pitch sounds once
    if (note->on && !note_off_rt(rt, c->out, ev->number, offset))
        return;
    uint8_t msg[3] = {(uint8_t)(MIDI_NOTE_ON | c->channel),
                      (uint8_t)ev->number, (uint8_t)ev->value};
    if (!midi_buf_push(c->out, offset, msg, 3))
        return;
    *note = (SEQ_NOTE){.on = true,
                       .channel = c->channel,
                       .id = ev->id,
                       .start = ev->start,
                       .from = tick,
                       .off = tick + ev->length};
    rt->sounding++;
}

static int64_t div_floor(int64_t a, int64_t b) {
    int64_t q = a / b;
    return (a % b != 0 && a < 0) ? q - 1 : q;
}

// the clip's notes at ticks first..last, looping, and the note-offs due by
// last
static void clip_play_rt(SEQ_TRACK_RT *rt, const SEQ_CYCLE *c,
                         const SEQ_COMPILED *clip, int64_t first,
                         int64_t last) {
    int64_t ticks = clip->ticks;
    for (int64_t at = first; at <= last;) {
        int64_t base = div_floor(at, ticks) * ticks;
        for (size_t i = events_first_at(clip->events, clip->count,
                                        (uint32_t)(at - base));
             i < clip->count && base + clip->events[i].start <= last; i++) {
            int64_t tick = base + clip->events[i].start;
            notes_off_until_rt(rt, c, tick);
            note_on_rt(rt, c, &clip->events[i], tick);
        }
        at = base + ticks;
    }
    notes_off_until_rt(rt, c, last);
}

// the clip's ticks first..last, none while muted. A one-shot plays only its
// pass; once last reaches the pass's end it ends there, as a Stop would, and
// the track idles
static void clip_run_rt(SEQ_TRACK_RT *rt, const SEQ_CYCLE *c,
                        const SEQ_COMPILED *clip, int64_t first, int64_t last,
                        bool mute) {
    int64_t from = rt->pass * clip->ticks;
    int64_t to = from + clip->ticks;
    bool end = !clip->loop && last >= to;
    if (!clip->loop && first < from)
        first = from;
    if (end)
        last = to - 1;
    if (!mute)
        clip_play_rt(rt, c, clip, first, last);
    if (!end)
        return;
    rt->end_pending = !notes_end_rt(rt, c->out, tick_offset(rt, c, to));
    rt->clip_uid = 0;
}

// clip's tick at the beat: a loop's phase, a one-shot's tick kept inside its
// pass. Main reads it only while the clip plays
static uint32_t play_tick_rt(const SEQ_TRACK_RT *rt, const SEQ_CYCLE *c,
                             const SEQ_COMPILED *clip, double beat) {
    if (!clip)
        return 0;
    int64_t ticks = clip->ticks;
    int64_t tick = tick_after(rt, c, beat) - 1;
    if (clip->loop)
        return (uint32_t)(tick - div_floor(tick, ticks) * ticks);
    tick -= rt->pass * ticks;
    if (tick < 0)
        return 0;
    return (uint32_t)(tick < ticks ? tick : ticks - 1);
}

// a sounding note's event in clip, NULL once removed, moved or re-pitched
static const SEQ_EVENT *note_event(const SEQ_COMPILED *clip, int pitch,
                                   const SEQ_NOTE *note) {
    for (size_t i = events_first_at(clip->events, clip->count, note->start);
         i < clip->count && clip->events[i].start == note->start; i++)
        if (clip->events[i].id == note->id)
            return clip->events[i].number == pitch ? &clip->events[i] : NULL;
    return NULL;
}

// a new plan: a sounding note ends where its event now does, now if it left
// clip (NULL: the clip is gone)
static void notes_check_rt(SEQ_TRACK_RT *rt, const SEQ_COMPILED *clip,
                           MIDI_BUF *out) {
    for (int p = 0; rt->sounding > 0 && p <= SEQ_NOTE_MAX; p++) {
        SEQ_NOTE *note = &rt->notes[p];
        if (!note->on)
            continue;
        const SEQ_EVENT *ev = clip ? note_event(clip, p, note) : NULL;
        if (ev)
            note->off = note->from + ev->length;
        else
            note_off_rt(rt, out, p, 0);
    }
}

// the first origin + i * step after from, i whole - the estimate may round
// either way
static double line_after(double origin, double step, double from) {
    double i = floor((from - origin) / step) + 1;
    while (origin + (i - 1) * step > from)
        i--;
    while (origin + i * step <= from)
        i++;
    return origin + i * step;
}

// the first boundary of quant in the cycle's grid range, false for none. Bar
// lines are the transport's, a beat line every beat from one
static bool boundary_rt(const TRANSPORT_POS *pos, int quant, double *out) {
    double from = pos->grid_from;
    if (quant == SEQ_QUANT_OFF)
        // the cycle's first frame, unless a followed beat starts behind
        *out = pos->music.beat > from ? pos->music.beat
                                      : nextafter(from, INFINITY);
    else
        *out = line_after(pos->meter_beat,
                          quant == SEQ_QUANT_BAR ? pos->music.bpb : 1, from);
    return *out <= pos->grid_to;
}

static void track_cycle_rt(SEQ_TRACK_RT *rt, const SEQ_PLAN *plan,
                           MIDI_BUF *out) {
    PRM_CONTAIN *params = rt->params;
    param_msgs_process(params, 1);
    int channel = (int)param_get_value(
                      params, rt->val[SEQ_TRACK_PARAM_CHANNEL], 1) - 1;
    bool mute =
        param_get_value(params, rt->val[SEQ_TRACK_PARAM_MUTE], 1) != 0;
    int quant = (int)param_get_value(params, rt->val[SEQ_TRACK_PARAM_QUANT], 1);
    const TRANSPORT_POS *pos = transport_get_rt(rt->transport);
    SEQ_CYCLE c = {.pos = pos,
                   .out = out,
                   .tick_rate = SEQ_TICKS_WHOLE / pos->music.beat_type,
                   .channel = (uint8_t)channel};
    // what a full out kept from ending: nothing started after it in that
    // cycle (out stayed full), so all that sounds goes. The ends from here to
    // the cycle's first note-on are at most one note-off a pitch: they fit
    if (rt->end_pending)
        rt->end_pending = !notes_end_rt(rt, out, 0);

    // the clip was removed since
    if (rt->queued.kind == SEQ_REQ_LAUNCH &&
        !track_plan_find(plan, rt->queued.clip_uid))
        rt->queued.kind = SEQ_REQ_NONE;
    const SEQ_COMPILED *clip = track_plan_find(plan, rt->clip_uid);
    if (!clip)
        rt->clip_uid = 0;
    if (rt->queued.kind == SEQ_REQ_STOP && rt->clip_uid == 0)
        rt->queued.kind = SEQ_REQ_NONE;
    if (plan && plan->gen != rt->plan_seen) {
        notes_check_rt(rt, clip, out);
        rt->plan_seen = plan->gen;
    }
    // Loop turned off: the pass that holds the next tick is the last, none
    // before the anchor
    if (clip && rt->clip_loop && !clip->loop) {
        int64_t next = tick_after(rt, &c, pos->grid_from);
        rt->pass = next > 0 ? div_floor(next, clip->ticks) : 0;
    }
    if (clip)
        rt->clip_loop = clip->loop;

    // the grid ranges of a run join, a gap is a locate. A new beat_type maps
    // beats to other ticks
    bool jumped = pos->rolling && rt->rolling &&
                  (pos->grid_from != rt->grid_to ||
                   pos->music.beat_type != rt->beat_type);
    if (!pos->rolling || jumped || mute)
        notes_end_rt(rt, out, 0);
    rt->rolling = pos->rolling;
    rt->grid_to = pos->grid_to;
    rt->beat_type = pos->music.beat_type;
    if (pos->rolling) {
        int64_t first = tick_after(rt, &c, pos->grid_from);
        double at = 0;
        if (rt->queued.kind != SEQ_REQ_NONE && boundary_rt(pos, quant, &at)) {
            // up to the boundary, the next clip's from it
            if (clip)
                clip_run_rt(rt, &c, clip, first,
                            tick_after(rt, &c, nextafter(at, -INFINITY)) - 1,
                            mute);
            rt->end_pending =
                !notes_end_rt(rt, out, transport_offset_at(pos, at));
            rt->clip_uid =
                rt->queued.kind == SEQ_REQ_LAUNCH ? rt->queued.clip_uid : 0;
            rt->queued.kind = SEQ_REQ_NONE;
            rt->anchor = at;
            clip = track_plan_find(plan, rt->clip_uid);
            rt->clip_loop = clip && clip->loop;
            rt->pass = 0;
            first = 0;
        }
        if (clip)
            clip_run_rt(rt, &c, clip, first,
                        tick_after(rt, &c, pos->grid_to) - 1, mute);
    }
    // stopped, grid_to is the beat it stands at
    rt->tick = play_tick_rt(rt, &c, clip, pos->grid_to);
}

// main reads the fields only between two even play_seq values that agree
static void play_publish_rt(SEQ_TRACK_RT *rt) {
    unsigned int seq = atomic_load(&rt->play_seq);
    atomic_store(&rt->play_seq, seq + 1);
    atomic_store(&rt->play_clip, rt->clip_uid);
    atomic_store(&rt->play_tick, rt->tick);
    if (rt->queued.kind == SEQ_REQ_NONE)
        atomic_store(&rt->play_done, rt->reqs_taken);
    atomic_store(&rt->play_seq, seq + 2);
}

// GRAPH_PROCESS_FN
static bool track_process_rt(void *arg, NFRAMES_T nframes) {
    (void)nframes;
    SEQ_TRACK_RT *rt = (SEQ_TRACK_RT *)arg;
    // before the plan: a launch is pushed only once a plan has its clip
    SEQ_REQ req;
    while (ring_buffer_read(rt->reqs, &req, sizeof(req)) == 1) {
        rt->queued = req;
        rt->reqs_taken++;
    }
    const SEQ_PLAN *plan = atomic_load(&rt->plan);
    if (plan)
        atomic_store(&rt->ack, plan->gen);
    MIDI_BUF *out = graph_port_midi_rt(rt->port);
    if (atomic_load(&rt->halt)) {
        // the edges' delays would hold the note-offs past the last cycle
        graph_port_midi_flush_rt(rt->port);
        if (notes_end_rt(rt, out, 0))
            atomic_store(&rt->halted, true);
        return true;
    }
    track_cycle_rt(rt, plan, out);
    play_publish_rt(rt);
    if (rt->clip_uid == 0 && rt->queued.kind == SEQ_REQ_NONE &&
        rt->sounding == 0)
        atomic_store(&rt->idle_at, rt->reqs_taken);
    return true;
}

// a plan of the track's clips as last compiled replaces the old one. -1 when
// a clip has no compile yet or on failure
static int track_publish(SEQUENCER *seq, SEQ_TRACK *track) {
    size_t count = 0;
    for (unsigned int i = 0; i < seq->clips.count; i++) {
        const SEQ_CLIP *clip = (SEQ_CLIP *)store_ordered(&seq->clips, i);
        if (clip->item.parent_uid != track->item.uid)
            continue;
        if (!clip->compiled)
            return -1;
        count++;
    }
    SEQ_PLAN *plan = malloc(sizeof(SEQ_PLAN) + sizeof(SEQ_PLAN_CLIP) * count);
    if (!plan)
        return -1;
    plan->count = 0;
    for (unsigned int i = 0; i < seq->clips.count; i++) {
        SEQ_CLIP *clip = (SEQ_CLIP *)store_ordered(&seq->clips, i);
        if (clip->item.parent_uid != track->item.uid)
            continue;
        clip->compiled->refs++;
        plan->clips[plan->count++] =
            (SEQ_PLAN_CLIP){.uid = clip->item.uid, .compiled = clip->compiled};
    }
    SEQ_TRACK_RT *rt = track->rt;
    plan->gen = ++rt->plan_gen;
    plan->free_at = 0;
    plan->retired_next = NULL;
    SEQ_PLAN *old = atomic_exchange(&rt->plan, plan);
    if (old) {
        old->free_at = plan->gen;
        old->retired_next = rt->retired;
        rt->retired = old;
    }
    track->plan_stale = false;
    return 0;
}

static int track_request(SEQ_TRACK *track, SeqReqKind kind, uint32_t uid) {
    SEQ_REQ req = {.kind = kind, .clip_uid = uid};
    if (ring_buffer_write(track->rt->reqs, &req, sizeof(req)) != 1)
        return -1;
    track->rt->reqs_sent++;
    track->rt->req_last = req;
    return 0;
}

int seq_update(SEQUENCER *seq) {
    if (!seq)
        return -1;
    int ret = 0;
    for (unsigned int i = 0; i < seq->clips.count; i++) {
        SEQ_CLIP *clip = (SEQ_CLIP *)store_ordered(&seq->clips, i);
        if (!clip_stale(clip))
            continue;
        SEQ_COMPILED *compiled = clip_compile(clip);
        if (!compiled) {
            ret = -1;
            continue;
        }
        compiled_release(clip->compiled);
        clip->compiled = compiled;
        clip->compiled_from = clip->events_generation;
        clip_track(seq, clip)->plan_stale = true;
    }
    for (unsigned int i = 0; i < seq->tracks.count; i++) {
        SEQ_TRACK *track = (SEQ_TRACK *)store_ordered(&seq->tracks, i);
        param_msgs_process(track->item.params, 0);
        track_rt_reclaim(track->rt);
        if (track->plan_stale && track_publish(seq, track) != 0)
            ret = -1;
    }
    return ret;
}

int seq_clip_launch(SEQUENCER *seq, int clip_id) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    if (!clip)
        return -1;
    SEQ_TRACK *track = clip_track(seq, clip);
    seq_update(seq);
    // [main-thread] publishes the plans
    if (!track_plan_find(atomic_load(&track->rt->plan), clip->item.uid))
        return -1;
    return track_request(track, SEQ_REQ_LAUNCH, clip->item.uid);
}

int seq_track_stop(SEQUENCER *seq, int track_id) {
    SEQ_TRACK *track = track_get(seq, track_id);
    return track ? track_request(track, SEQ_REQ_STOP, 0) : -1;
}
