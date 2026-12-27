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
#define SEQ_BEND_MIN (-8192)
#define SEQ_BEND_MAX 8191
// what a track's queue to main holds
#define SEQ_TAKES 1024
// recordings a track keeps: the open one and one ending
#define SEQ_RECS 2
// ticks Replace's erases gather before they go to main
#define SEQ_ERASE_STEP SEQ_PPQ
// a recorded controller moves until this many ticks after its last message
#define SEQ_CTL_HOLD SEQ_PPQ

// owner ids of a track's params, 0 stays "no owner id"
enum seqTrackParamId {
    SEQ_TRACK_PARAM_NONE = 0,
    SEQ_TRACK_PARAM_CHANNEL,
    SEQ_TRACK_PARAM_MUTE,
    SEQ_TRACK_PARAM_QUANT,
    SEQ_TRACK_PARAM_ARM,
    SEQ_TRACK_PARAM_MONITOR,
    SEQ_TRACK_PARAM_REC_MODE,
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

// a channel's controllers: the CCs by number, then one of each other kind
enum seqCtlSlot {
    SEQ_CTL_BEND = SEQ_CCS,
    SEQ_CTL_PRESSURE,
    SEQ_CTL_PROGRAM,
    SEQ_CTLS
};

// what a controller's value is before its first point in a clip
typedef enum {
    // the first point's; the clip leaves it at its last one
    SEQ_CTL_FIRST_POINT = 0,
    // at rest, 0, where it also goes back to once the clip stops
    SEQ_CTL_REST,
    // none: its points act once, a value is never sent ahead of them
    SEQ_CTL_ONCE,
} SeqCtlRule;

static const uint8_t ctl_rules[SEQ_CTLS] = {
    [MIDI_CC_SUSTAIN] = SEQ_CTL_REST,
    [SEQ_CTL_BEND] = SEQ_CTL_REST,
    [SEQ_CTL_PRESSURE] = SEQ_CTL_REST,
    // data entry, increment and decrement: of the parameter CC 98-101 chose
    [6] = SEQ_CTL_ONCE,
    [38] = SEQ_CTL_ONCE,
    [96] = SEQ_CTL_ONCE,
    [97] = SEQ_CTL_ONCE,
};

typedef enum {
    SEQ_REQ_NONE = 0,
    SEQ_REQ_LAUNCH,
    SEQ_REQ_STOP,
    SEQ_REQ_RECORD,
    SEQ_REQ_RECORD_END,
} SeqReqKind;

typedef struct {
    SeqReqKind kind;
    uint32_t clip_uid; // all but STOP
} SEQ_REQ;

typedef enum {
    SEQ_TAKE_NOTE = 0,
    SEQ_TAKE_POINT,
    SEQ_TAKE_ERASE,
    SEQ_TAKE_ERASE_CTL,
} SeqTakeKind;

// what a recording hands main, start and length in clip ticks. NOTE: number is
// the pitch, value the velocity. POINT: number is the controller's slot. The
// erases take what starts in [start, start + length): ERASE the events with
// ids up to id_max, ERASE_CTL the points of the slot number, those of earlier
// takes too
typedef struct {
    uint32_t clip_uid;
    uint32_t start;
    uint32_t length;
    uint32_t id_max;
    float value;
    uint8_t kind;
    uint8_t number;
} SEQ_TAKE;

// a key down while recording, from its note-on's tick
typedef struct {
    bool on;
    uint8_t velocity;
    int64_t from;
} SEQ_HELD;

// a controller while recording: at is its last message's tick, value that
// one's. While it moves its older points up to until are erased and do not
// play
typedef struct {
    bool moves;
    float value;
    int64_t at;
    int64_t until;
} SEQ_MOVE;

// a recording into a clip, in ticks from its anchor as playback counts them,
// in compensated time: it takes the events in [from, to) and is over once now
// reaches to. Replace: the events the clip had at its start (ids up to id_max)
// starting in the clip length from `from`, up to to, are erased as now passes
// them; while it lasts they do not play
typedef struct {
    uint32_t clip_uid; // 0 = none
    bool replace;
    uint32_t id_max;
    double anchor;
    int64_t from;
    int64_t to; // INT64_MAX while open
    int64_t now;
    int64_t erased;
    unsigned int held_count;
    SEQ_HELD held[SEQ_NOTE_MAX + 1];
    unsigned int moves_count;
    SEQ_MOVE moves[SEQ_CTLS];
} SEQ_REC;

// a compiled clip's points of one controller: count of SEQ_COMPILED.points
// from first
typedef struct {
    uint32_t first;
    uint32_t count;
    uint16_t slot;
} SEQ_CTL;

// the events that play inside a clip, notes cut at its end, in play order.
// Shared by the clip and the plans listing it, never changed once published
typedef struct {
    unsigned int refs; // [main-thread] holders, freed at 0
    uint32_t ticks;
    // false: a one-shot
    bool loop;
    // the largest id of the events, 0 for none
    uint32_t id_max;
    size_t count;
    // the controllers in the order their values go out, and each one's points
    // in order as indexes of events. Both after the events in one block
    size_t ctl_count;
    const SEQ_CTL *ctls;
    const uint32_t *points;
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
    // the playing clip, 0 = none, and its tick; the clip recording, 0 = none
    uint32_t clip_uid;
    uint32_t tick;
    uint32_t rec_uid;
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

// which controllers' values go out ahead of the next tick a clip plays
typedef enum {
    SEQ_CHASE_NONE = 0,
    // those that are not what the track sent last
    SEQ_CHASE_CHANGED,
    SEQ_CHASE_ALL,
} SeqChase;

// a track's side its process reads, the node's user_data. The graph releases
// it once no plan runs the node, so it outlives the track - the params too
typedef struct {
    // the newest plan and the gen the process last loaded
    _Atomic(SEQ_PLAN *) plan;
    atomic_uint ack;
    // [main-thread] -> [audio-thread]
    RING_BUFFER *reqs;
    // [audio-thread] -> [main-thread]: what recordings take and erase
    RING_BUFFER *takes;
    // [audio-thread] -> [main-thread]: takes the queue had no room for,
    // echoed messages the out had none for
    atomic_uint takes_lost;
    atomic_uint echo_lost;
    // set before the node runs, never changed. params: the track's
    TRANSPORT *transport;
    GRAPH_PORT *out;
    GRAPH_PORT *in;
    PRM_CONTAIN *params;
    // val_ids by seqTrackParamId
    int val[SEQ_TRACK_PARAM_COUNT];
    // [main-thread] -> [audio-thread]: end the notes, send nothing more;
    // [audio-thread] -> [main-thread]: done
    atomic_bool halt;
    atomic_bool halted;
    // [audio-thread] -> [main-thread]: reqs_taken as of the last cycle that
    // ended with nothing playing, queued or sounding; whether the last cycle
    // ended with echoed notes or pedals on
    atomic_uint idle_at;
    atomic_bool echo_held;
    // [audio-thread] -> [main-thread]: a SEQ_PLAY each cycle, a seqlock -
    // play_seq is odd while the process writes the fields. All seq_cst, so
    // main's field loads stay between its two play_seq loads
    atomic_uint play_seq;
    atomic_uint play_clip;
    atomic_uint play_tick;
    atomic_uint play_rec;
    atomic_uint play_done;
    // [main-thread]
    unsigned int plan_gen;
    SEQ_PLAN *retired;
    unsigned int reqs_sent;
    // the newest request sent, the last whole SEQ_PLAY read
    SEQ_REQ req_last;
    SEQ_PLAY play;
    // takes read from the queue that are not in their clips yet
    SEQ_TAKE *pending;
    size_t pending_count;
    size_t pending_cap;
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
    // by controller slot: the value the clips last sent on channel (NAN for
    // none), and whether they left it off rest there
    uint8_t channel;
    float ctl_sent[SEQ_CTLS];
    bool ctl_off[SEQ_CTLS];
    unsigned int ctl_off_count;
    SeqChase chase;
    // what a full out kept from ending at a switch or a one-shot's end: it
    // ends at the next cycle's first frame
    bool end_pending;
    SEQ_REC recs[SEQ_RECS];
    // the echo merged with what the track plays
    MIDI_BUF *mix;
    // pitches the echo left on, by their channel + 1 (0 = off), and the
    // controllers it left off rest
    uint8_t echo_on[SEQ_NOTE_MAX + 1];
    unsigned int echo_count;
    MIDI_CTL_HELD echo_ctls;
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
// order: the slots of the count live items in their order. Only the arrays grow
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
    SEQ_EDITED_FN edited;
    void *edited_arg;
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

// item's slot id, -1 on failure. at: its index in the order, at most count
static int store_push(SEQ_STORE *store, SEQ_ITEM *item, unsigned int at) {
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
    memmove(&store->order[at + 1], &store->order[at],
            sizeof(int) * (store->count - at));
    store->order[at] = (int)slot;
    store->count++;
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

// a new item's uid: a new one for 0, else the given one when it was handed
// out (next is the newest) and no item has it. 0 when refused
static uint32_t store_uid_take(const SEQ_STORE *store, uint32_t *next,
                               uint32_t uid) {
    if (uid == 0)
        return ++*next;
    if (uid > *next || store_find_uid(store, uid) >= 0)
        return 0;
    return uid;
}

// the order index where the place-th item of parent_uid goes, the end past
// its last
static unsigned int store_place_at(const SEQ_STORE *store, uint32_t parent_uid,
                                   unsigned int place) {
    for (unsigned int i = 0; i < store->count; i++)
        if (store_ordered(store, i)->parent_uid == parent_uid && place-- == 0)
            return i;
    return store->count;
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

// the enums by name, Channel a plain number
static unsigned int track_val_to_string(const void *user_data, int val_id,
                                        PARAM_T value, char *ret_string,
                                        uint32_t string_len) {
    const SEQ_TRACK_RT *rt = (const SEQ_TRACK_RT *)user_data;
    if (!rt || !ret_string || string_len == 0)
        return 0;
    static const char *const off_on[] = {"Off", "On"};
    static const char *const quant_names[] = {"Bar", "Beat", "Off"};
    static const char *const monitor_names[] = {"Off", "Auto", "In"};
    static const char *const rec_mode_names[] = {"Overdub", "Replace"};
    const char *name = NULL;
    if ((val_id == rt->val[SEQ_TRACK_PARAM_MUTE] ||
         val_id == rt->val[SEQ_TRACK_PARAM_ARM]) &&
        value >= 0 && value <= 1)
        name = off_on[(int)value];
    else if (val_id == rt->val[SEQ_TRACK_PARAM_QUANT] &&
             value >= SEQ_QUANT_BAR && value <= SEQ_QUANT_OFF)
        name = quant_names[(int)value];
    else if (val_id == rt->val[SEQ_TRACK_PARAM_MONITOR] &&
             value >= SEQ_MONITOR_OFF && value <= SEQ_MONITOR_IN)
        name = monitor_names[(int)value];
    else if (val_id == rt->val[SEQ_TRACK_PARAM_REC_MODE] &&
             value >= SEQ_REC_OVERDUB && value <= SEQ_REC_REPLACE)
        name = rec_mode_names[(int)value];
    int written = name ? snprintf(ret_string, string_len, "%s", name)
                       : snprintf(ret_string, string_len, "%g", value);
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
    rt->val[SEQ_TRACK_PARAM_ARM] =
        param_add_param(params, "Arm", "arm", 0, 0, 1, 1, 0,
                        SEQ_TRACK_PARAM_ARM, PARAM_FLAG_ENUM, 0, NULL);
    rt->val[SEQ_TRACK_PARAM_MONITOR] = param_add_param(
        params, "Monitor", "monitor", SEQ_MONITOR_AUTO, SEQ_MONITOR_OFF,
        SEQ_MONITOR_IN, 1, 0, SEQ_TRACK_PARAM_MONITOR, PARAM_FLAG_ENUM, 0,
        NULL);
    rt->val[SEQ_TRACK_PARAM_REC_MODE] = param_add_param(
        params, "Rec_Mode", "rec_mode", SEQ_REC_OVERDUB, SEQ_REC_OVERDUB,
        SEQ_REC_REPLACE, 1, 0, SEQ_TRACK_PARAM_REC_MODE, PARAM_FLAG_ENUM, 0,
        NULL);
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

// the compiled clip in plan, NULL when the plan lacks it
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
    atomic_init(&rt->echo_held, false);
    atomic_init(&rt->play_seq, 0U);
    atomic_init(&rt->play_clip, 0U);
    atomic_init(&rt->play_tick, 0U);
    atomic_init(&rt->play_rec, 0U);
    atomic_init(&rt->play_done, 0U);
    atomic_init(&rt->takes_lost, 0U);
    atomic_init(&rt->echo_lost, 0U);
    rt->transport = transport;
    rt->reqs = ring_buffer_init(sizeof(SEQ_REQ), SEQ_REQ_QUEUE);
    rt->takes = ring_buffer_init(sizeof(SEQ_TAKE), SEQ_TAKES);
    rt->mix = midi_buf_new(MIDI_PORT_BUF_SIZE);
    for (int i = 0; i < SEQ_CTLS; i++)
        rt->ctl_sent[i] = NAN;
    if (!rt->reqs || !rt->takes || !rt->mix) {
        ring_buffer_clean(rt->reqs);
        ring_buffer_clean(rt->takes);
        midi_buf_free(rt->mix);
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
    ring_buffer_clean(rt->takes);
    midi_buf_free(rt->mix);
    free(rt->pending);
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
// ended a cycle idle, with nothing echoed on - with no request it stays so,
// an echo the cycle running starts it ends
static bool track_halt(SEQ_TRACK *track) {
    SEQ_TRACK_RT *rt = track->rt;
    atomic_store(&rt->halt, true);
    return !atomic_load(&rt->halted) &&
           (atomic_load(&rt->idle_at) != rt->reqs_sent ||
            atomic_load(&rt->echo_held));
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

uint32_t seq_track_add(SEQUENCER *seq, uint32_t uid, uint32_t num,
                       unsigned int place) {
    if (!seq)
        return 0;
    uid = store_uid_take(&seq->tracks, &next_track_uid, uid);
    if (uid == 0)
        return 0;
    SEQ_TRACK *track = (SEQ_TRACK *)calloc(1, sizeof(SEQ_TRACK));
    if (!track)
        return 0;
    item_init(&track->item, seq, &seq->tracks, 0, uid, num, SEQ_TRACK_WORD);
    track->rt = track_rt_new(seq->transport);
    if (track->rt && track_params_init(track) == 0)
        track->node = graph_node_add(seq->graph, seq->track_tag,
                                     track->item.uid, GRAPH_NODE_PLAIN,
                                     track_process_rt, track->rt);
    // no plan runs the node yet
    if (track->node) {
        track->rt->out =
            graph_port_create(seq->graph, track->node, PORT_TYPE_MIDI,
                              PORT_FLOW_OUTPUT, SEQ_TRACK_OUT_NAME);
        track->rt->in =
            graph_port_create(seq->graph, track->node, PORT_TYPE_MIDI,
                              PORT_FLOW_INPUT, SEQ_TRACK_IN_NAME);
    }
    if (track->node && track->rt->out && track->rt->in)
        track->item.self_id = store_push(
            &seq->tracks, &track->item, store_place_at(&seq->tracks, 0, place));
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

bool seq_track_armed(SEQUENCER *seq, int track_id) {
    SEQ_TRACK *track = track_get(seq, track_id);
    return track && param_get_value(track->item.params,
                                    track->rt->val[SEQ_TRACK_PARAM_ARM],
                                    0) != 0;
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

uint32_t seq_clip_add(SEQUENCER *seq, int track_id, uint32_t uid, uint32_t num,
                      unsigned int place) {
    SEQ_TRACK *track = track_get(seq, track_id);
    if (!track)
        return 0;
    uid = store_uid_take(&seq->clips, &next_clip_uid, uid);
    if (uid == 0)
        return 0;
    SEQ_CLIP *clip = (SEQ_CLIP *)calloc(1, sizeof(SEQ_CLIP));
    if (!clip)
        return 0;
    item_init(&clip->item, seq, &seq->clips, track->item.uid, uid, num,
              SEQ_CLIP_WORD);
    if (clip_params_init(clip) == 0)
        clip->item.self_id =
            store_push(&seq->clips, &clip->item,
                       store_place_at(&seq->clips, track->item.uid, place));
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
    uint32_t uid =
        seq_clip_add(seq, store_find_uid(&seq->tracks, clip->item.parent_uid),
                     0, 0, SEQ_PLACE_END);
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
                         .rec_uid = atomic_load(&rt->play_rec),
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
    SeqReqKind kind = waits ? rt->req_last.kind : SEQ_REQ_NONE;
    bool its = rt->req_last.clip_uid == uid;
    uint32_t flags = 0;
    if (play.clip_uid == uid) {
        flags |= SEQ_CLIP_PLAYING;
        if (out_tick)
            *out_tick = play.tick;
        if (kind == SEQ_REQ_STOP)
            flags |= SEQ_CLIP_STOPPING;
    }
    if (its && (kind == SEQ_REQ_LAUNCH ||
                (kind == SEQ_REQ_RECORD && play.clip_uid != uid)))
        flags |= SEQ_CLIP_QUEUED;
    if (play.rec_uid == uid) {
        flags |= SEQ_CLIP_RECORDING;
        // what replaces the clip or ends its recording at the boundary
        if (kind == SEQ_REQ_STOP || kind == SEQ_REQ_LAUNCH ||
            (kind == SEQ_REQ_RECORD && !its) ||
            (kind == SEQ_REQ_RECORD_END && its))
            flags |= SEQ_CLIP_REC_STOPPING;
    } else if (its && kind == SEQ_REQ_RECORD) {
        flags |= SEQ_CLIP_REC_QUEUED;
    }
    return flags;
}

// the controller a point moves, -1 for a note
static int ctl_slot(const SEQ_EVENT *ev) {
    switch (ev->kind) {
    case SEQ_EVENT_CC:
        return ev->number;
    case SEQ_EVENT_PITCH_BEND:
        return SEQ_CTL_BEND;
    case SEQ_EVENT_PRESSURE:
        return SEQ_CTL_PRESSURE;
    case SEQ_EVENT_PROGRAM:
        return SEQ_CTL_PROGRAM;
    default:
        return -1;
    }
}

// the point of slot with value at start
static SEQ_EVENT ctl_point(int slot, uint32_t start, float value) {
    SEQ_EVENT ev = {.start = start, .value = value};
    if (slot < SEQ_CCS) {
        ev.kind = SEQ_EVENT_CC;
        ev.number = (uint16_t)slot;
    } else {
        ev.kind = slot == SEQ_CTL_BEND       ? SEQ_EVENT_PITCH_BEND
                  : slot == SEQ_CTL_PRESSURE ? SEQ_EVENT_PRESSURE
                                             : SEQ_EVENT_PROGRAM;
    }
    return ev;
}

static bool event_accepted(const SEQ_EVENT *ev) {
    return ev->kind < SEQ_EVENT_KIND_COUNT &&
           (ev->kind != SEQ_EVENT_CC || ev->number < SEQ_CCS);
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

static int id_cmp(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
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
                          uint32_t to, uint32_t kinds, uint32_t number,
                          SEQ_EVENTS_ITER *it) {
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
    it->number = number;
}

const SEQ_EVENT *seq_events_iter_next(SEQ_EVENTS_ITER *it) {
    if (!it)
        return NULL;
    while (it->at < it->count && it->events[it->at].start < it->to) {
        const SEQ_EVENT *ev = &it->events[it->at++];
        if ((it->kinds & SEQ_KIND_BIT(ev->kind)) &&
            (it->number == SEQ_NUMBER_ANY || it->number == ev->number) &&
            (uint64_t)ev->start + event_span(ev) > it->from)
            return ev;
    }
    return NULL;
}

size_t seq_events_query(SEQUENCER *seq, int clip_id, uint32_t from,
                        uint32_t to, uint32_t kinds, uint32_t number,
                        SEQ_EVENT *out, size_t cap) {
    if (cap > 0 && !out)
        return 0;
    SEQ_EVENTS_ITER it;
    seq_events_iter_init(seq, clip_id, from, to, kinds, number, &it);
    size_t total = 0;
    for (const SEQ_EVENT *ev; (ev = seq_events_iter_next(&it)); total++)
        if (total < cap)
            out[total] = *ev;
    return total;
}

// whole and in lo-hi, lo for a NAN. Never -0: undo images are compared byte
// for byte
static float value_clamp(float value, float lo, float hi) {
    if (!(value > lo))
        return lo;
    return value < hi ? roundf(value) + 0.0f : hi;
}

// the fields into the kind's ranges, start and length into the clip unless
// they are was's. A start past the end (a kept event's) leaves 1 tick of room
static void event_clamp(SEQ_EVENT *ev, const SEQ_EVENT *was, uint32_t ticks) {
    if ((!was || ev->start != was->start) && ev->start >= ticks)
        ev->start = ticks - 1;
    if (ev->kind != SEQ_EVENT_NOTE) {
        bool bend = ev->kind == SEQ_EVENT_PITCH_BEND;
        ev->value = value_clamp(ev->value, bend ? SEQ_BEND_MIN : 0,
                                bend ? SEQ_BEND_MAX : 127);
        if (ev->kind != SEQ_EVENT_CC)
            ev->number = 0;
        ev->length = 0;
        ev->lane = 0;
        return;
    }
    if (ev->number > SEQ_NOTE_MAX)
        ev->number = SEQ_NOTE_MAX;
    if (ev->lane >= SEQ_LANES)
        ev->lane = SEQ_LANES - 1;
    ev->value = value_clamp(ev->value, 1, SEQ_NOTE_MAX);
    if (was && was->kind == SEQ_EVENT_NOTE && ev->length == was->length) {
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
// two at one start goes (id 0), as the older of two points of a controller
static void events_trim(SEQ_EVENT *work, size_t n) {
    size_t last[SEQ_NOTE_MAX + 1];
    for (int p = 0; p <= SEQ_NOTE_MAX; p++)
        last[p] = SIZE_MAX;
    size_t last_point[SEQ_CTLS];
    for (int s = 0; s < SEQ_CTLS; s++)
        last_point[s] = SIZE_MAX;
    for (size_t i = 0; i < n; i++) {
        SEQ_EVENT *ev = &work[i];
        if (ev->id == 0)
            continue;
        int slot = ctl_slot(ev);
        if (slot >= 0) {
            size_t was = last_point[slot];
            if (was != SIZE_MAX && work[was].start == ev->start)
                work[was].id = 0;
            last_point[slot] = i;
            continue;
        }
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

// the ids own INSERTs keep: handed out before, none the clip's (index, its n
// ids sorted), none twice
static SeqEventsResult inserts_own_check(const SEQ_EDIT *edits, size_t count,
                                         size_t own, const SEQ_ID_AT *index,
                                         size_t n) {
    if (own == 0)
        return SEQ_EVENTS_OK;
    uint32_t *ids = malloc(sizeof(uint32_t) * own);
    if (!ids)
        return SEQ_EVENTS_ERR_ALLOC;
    size_t k = 0;
    for (size_t i = 0; i < count; i++)
        if (edits[i].op == SEQ_EDIT_INSERT && edits[i].event.id != 0)
            ids[k++] = edits[i].event.id;
    qsort(ids, k, sizeof(uint32_t), id_cmp);
    SeqEventsResult res = SEQ_EVENTS_OK;
    for (size_t i = 0; i < k; i++) {
        SEQ_ID_AT key = {.id = ids[i]};
        if (ids[i] > next_event_id || (i > 0 && ids[i] == ids[i - 1]) ||
            (n > 0 &&
             bsearch(&key, index, n, sizeof(SEQ_ID_AT), id_at_cmp))) {
            res = SEQ_EVENTS_ERR_ID;
            break;
        }
    }
    free(ids);
    return res;
}

// what before (n events, index its ids sorted) lost or changed on the way to
// after (kept, index_after), and the ids after added, by id into out. Returns
// how many
static size_t events_touched(const SEQ_EVENT *before, const SEQ_ID_AT *index,
                             size_t n, const SEQ_EVENT *after,
                             const SEQ_ID_AT *index_after, size_t kept,
                             SEQ_TOUCHED *out) {
    size_t count = 0;
    size_t i = 0;
    size_t j = 0;
    while (i < n || j < kept) {
        if (j == kept || (i < n && index[i].id < index_after[j].id)) {
            out[count++] = (SEQ_TOUCHED){.was = before[index[i++].at]};
        } else if (i == n || index_after[j].id < index[i].id) {
            out[count++] = (SEQ_TOUCHED){.was = {.id = index_after[j++].id},
                                         .absent = true};
        } else {
            const SEQ_EVENT *was = &before[index[i++].at];
            if (!event_same(was, &after[index_after[j++].at]))
                out[count++] = (SEQ_TOUCHED){.was = *was};
        }
    }
    return count;
}

SeqEventsResult seq_events_edit(SEQUENCER *seq, int clip_id, SEQ_EDIT *edits,
                                size_t count, bool clamp_to_clip) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    if (!clip || (count > 0 && !edits))
        return SEQ_EVENTS_ERR_INVALID;
    if (count == 0)
        return SEQ_EVENTS_OK;
    size_t inserts = 0;
    size_t own = 0;
    for (size_t i = 0; i < count; i++) {
        SeqEditOp op = edits[i].op;
        if (op != SEQ_EDIT_INSERT && op != SEQ_EDIT_REMOVE &&
            op != SEQ_EDIT_SET)
            return SEQ_EVENTS_ERR_INVALID;
        if (op != SEQ_EDIT_REMOVE && !event_accepted(&edits[i].event))
            return SEQ_EVENTS_ERR_INVALID;
        if (op == SEQ_EDIT_INSERT) {
            inserts++;
            own += edits[i].event.id != 0;
        }
    }
    size_t n = clip->event_count;
    if (inserts - own > UINT32_MAX - next_event_id ||
        inserts > SIZE_MAX / sizeof(SEQ_EVENT) - n)
        return SEQ_EVENTS_ERR_ALLOC;
    SeqEventsResult res = SEQ_EVENTS_ERR_ALLOC;
    SEQ_EVENT *work = malloc(sizeof(SEQ_EVENT) * (n + inserts));
    SEQ_ID_AT *index = n > 0 ? malloc(sizeof(SEQ_ID_AT) * n) : NULL;
    SEQ_ID_AT *index_after = NULL;
    SEQ_TOUCHED *touched = NULL;
    if (!work || (n > 0 && !index))
        goto fail;
    if (n > 0) {
        memcpy(work, clip->events, sizeof(SEQ_EVENT) * n);
        for (size_t i = 0; i < n; i++)
            index[i] = (SEQ_ID_AT){.id = work[i].id, .at = i};
        qsort(index, n, sizeof(SEQ_ID_AT), id_at_cmp);
    }
    SeqEventsResult own_res = inserts_own_check(edits, count, own, index, n);
    if (own_res != SEQ_EVENTS_OK) {
        res = own_res;
        goto fail;
    }

    // unclamped, start + length still fits
    uint32_t ticks = clamp_to_clip ? clip_ticks(clip) : UINT32_MAX;
    uint32_t next_id = next_event_id;
    size_t used = n;
    for (size_t i = 0; i < count; i++) {
        SEQ_EVENT ev = edits[i].event;
        if (edits[i].op == SEQ_EDIT_INSERT) {
            if (ev.id == 0)
                ev.id = ++next_id;
            event_clamp(&ev, NULL, ticks);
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
        event_clamp(&ev, was, ticks);
        *was = ev;
    }
    qsort(work, used, sizeof(SEQ_EVENT), event_cmp);
    events_trim(work, used);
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

    bool same = kept == n;
    for (size_t i = 0; same && i < n; i++)
        same = event_same(&work[i], &clip->events[i]);
    if (same) {
        free(work);
        free(index);
        return SEQ_EVENTS_OK;
    }
    size_t touched_count = 0;
    if (seq->edited) {
        index_after = kept > 0 ? malloc(sizeof(SEQ_ID_AT) * kept) : NULL;
        touched = malloc(sizeof(SEQ_TOUCHED) * (n + kept));
        if ((kept > 0 && !index_after) || !touched) {
            res = SEQ_EVENTS_ERR_ALLOC;
            goto fail;
        }
        for (size_t i = 0; i < kept; i++)
            index_after[i] = (SEQ_ID_AT){.id = work[i].id, .at = i};
        if (kept > 0)
            qsort(index_after, kept, sizeof(SEQ_ID_AT), id_at_cmp);
        touched_count = events_touched(clip->events, index, n, work,
                                       index_after, kept, touched);
    }
    free(index);
    free(index_after);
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
        if (edits[i].op == SEQ_EDIT_INSERT && edits[i].event.id == 0)
            edits[i].event.id = ++next_event_id;
    if (seq->edited)
        seq->edited(seq->edited_arg, clip_id, touched, touched_count);
    free(touched);
    return SEQ_EVENTS_OK;
fail:
    free(work);
    free(index);
    free(index_after);
    free(touched);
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

// the edit keeps it at least 1, the top here keeps it a float
static void note_velocity_scale(SEQ_EVENT *note, const void *arg) {
    double value = note->value * *(const double *)arg / 100.0;
    note->value = value >= SEQ_NOTE_MAX ? SEQ_NOTE_MAX : (float)round(value);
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
    size_t count = clip->event_count;
    if (count == 0)
        return SEQ_EVENTS_OK;
    SEQ_EDIT *edits = malloc(sizeof(SEQ_EDIT) * count);
    if (!edits)
        return SEQ_EVENTS_ERR_ALLOC;
    for (size_t i = 0; i < count; i++)
        edits[i] = (SEQ_EDIT){.op = SEQ_EDIT_REMOVE,
                              .event = {.id = clip->events[i].id}};
    SeqEventsResult res = seq_events_edit(seq, clip_id, edits, count, false);
    free(edits);
    return res;
}

// how events of one tick go out: a bank, the program that takes it, the other
// controllers, then the notes that play with them
static int play_rank(int slot) {
    if (slot < 0)
        return 3;
    if (slot == 0 || slot == 32)
        return 0;
    return slot == SEQ_CTL_PROGRAM ? 1 : 2;
}

static int play_cmp(const void *a, const void *b) {
    const SEQ_EVENT *x = (const SEQ_EVENT *)a;
    const SEQ_EVENT *y = (const SEQ_EVENT *)b;
    if (x->start != y->start)
        return x->start < y->start ? -1 : 1;
    int rank = play_rank(ctl_slot(x)) - play_rank(ctl_slot(y));
    return rank != 0 ? rank : (x->id > y->id) - (x->id < y->id);
}

// ctls and points of the sorted events, per_ctl how many points a slot has
static void compiled_index(const SEQ_COMPILED *compiled,
                           const uint32_t *per_ctl, SEQ_CTL *ctls,
                           uint32_t *points) {
    uint32_t next[SEQ_CTLS];
    uint32_t at = 0;
    for (int rank = 0; rank < play_rank(-1); rank++) {
        for (int s = 0; s < SEQ_CTLS; s++) {
            if (per_ctl[s] == 0 || play_rank(s) != rank)
                continue;
            *ctls++ = (SEQ_CTL){
                .first = at, .count = per_ctl[s], .slot = (uint16_t)s};
            next[s] = at;
            at += per_ctl[s];
        }
    }
    for (size_t i = 0; i < compiled->count; i++) {
        int slot = ctl_slot(&compiled->events[i]);
        if (slot >= 0)
            points[next[slot]++] = (uint32_t)i;
    }
}

// what plays inside the clip as it is now. NULL on failure
static SEQ_COMPILED *clip_compile(const SEQ_CLIP *clip) {
    uint32_t ticks = clip_ticks(clip);
    size_t count = events_first_at(clip->events, clip->event_count, ticks);
    uint32_t per_ctl[SEQ_CTLS] = {0};
    size_t ctl_count = 0;
    size_t point_count = 0;
    for (size_t i = 0; i < count; i++) {
        int slot = ctl_slot(&clip->events[i]);
        if (slot < 0)
            continue;
        ctl_count += per_ctl[slot]++ == 0;
        point_count++;
    }
    SEQ_COMPILED *compiled =
        malloc(sizeof(SEQ_COMPILED) + sizeof(SEQ_EVENT) * count +
               sizeof(SEQ_CTL) * ctl_count + sizeof(uint32_t) * point_count);
    if (!compiled)
        return NULL;
    SEQ_CTL *ctls = (SEQ_CTL *)&compiled->events[count];
    uint32_t *points = (uint32_t *)&ctls[ctl_count];
    compiled->ctl_count = ctl_count;
    compiled->ctls = ctls;
    compiled->points = points;
    compiled->refs = 1;
    compiled->ticks = ticks;
    compiled->loop = clip_param(clip, SEQ_CLIP_PARAM_LOOP) != 0;
    compiled->count = count;
    compiled->id_max = 0;
    for (size_t i = 0; i < count; i++) {
        SEQ_EVENT ev = clip->events[i];
        if (ev.length > ticks - ev.start)
            ev.length = ticks - ev.start;
        compiled->events[i] = ev;
        if (ev.id > compiled->id_max)
            compiled->id_max = ev.id;
    }
    if (point_count > 0) {
        qsort(compiled->events, count, sizeof(SEQ_EVENT), play_cmp);
        compiled_index(compiled, per_ctl, ctls, points);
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

// false when out is full: the values go out again at the next tick played
static bool ctl_send_rt(SEQ_TRACK_RT *rt, MIDI_BUF *out, int slot, float value,
                        NFRAMES_T offset) {
    int v = (int)value;
    uint8_t msg[3] = {(uint8_t)(MIDI_CC | rt->channel), (uint8_t)slot,
                      (uint8_t)v};
    uint32_t size = 3;
    if (slot == SEQ_CTL_BEND) {
        v -= SEQ_BEND_MIN;
        msg[0] = (uint8_t)(MIDI_PITCH_BEND | rt->channel);
        msg[1] = (uint8_t)(v & 0x7F);
        msg[2] = (uint8_t)(v >> 7);
    } else if (slot >= SEQ_CCS) {
        msg[0] = (uint8_t)((slot == SEQ_CTL_PRESSURE ? MIDI_CHANNEL_PRESSURE
                                                     : MIDI_PROGRAM) |
                           rt->channel);
        msg[1] = (uint8_t)v;
        size = 2;
    }
    if (!midi_buf_push(out, offset, msg, size)) {
        rt->chase = SEQ_CHASE_ALL;
        return false;
    }
    rt->ctl_sent[slot] = value;
    if (ctl_rules[slot] == SEQ_CTL_REST) {
        bool off = value != 0;
        rt->ctl_off_count += off;
        rt->ctl_off_count -= rt->ctl_off[slot];
        rt->ctl_off[slot] = off;
    }
    return true;
}

// the controllers the clips left off rest go back to it. false when some are
// left
static bool ctls_rest_rt(SEQ_TRACK_RT *rt, MIDI_BUF *out, NFRAMES_T offset) {
    for (int s = 0; rt->ctl_off_count > 0 && s < SEQ_CTLS; s++)
        if (rt->ctl_off[s] && !ctl_send_rt(rt, out, s, 0, offset))
            return false;
    return true;
}

// what the clips left on ends. false when some is left
static bool sound_end_rt(SEQ_TRACK_RT *rt, MIDI_BUF *out, NFRAMES_T offset) {
    return ctls_rest_rt(rt, out, offset) && notes_end_rt(rt, out, offset);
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

// the nearest tick of beat, from anchor
static int64_t beat_tick(double anchor, const SEQ_CYCLE *c, double beat) {
    return (int64_t)llround((beat - anchor) * c->tick_rate);
}

static int64_t rec_tick(const SEQ_REC *r, const SEQ_CYCLE *c, double beat) {
    return beat_tick(r->anchor, c, beat);
}

// the beat the recording ends at
static double rec_end(const SEQ_REC *r, const SEQ_CYCLE *c) {
    return r->anchor + (double)r->to / c->tick_rate;
}

static void take_push_rt(SEQ_TRACK_RT *rt, const SEQ_TAKE *take) {
    if (ring_buffer_write(rt->takes, take, sizeof(*take)) != 1)
        atomic_fetch_add(&rt->takes_lost, 1);
}

// take for what starts in [from, to), split at the clip's end
static void rec_erase_push_rt(SEQ_TRACK_RT *rt, SEQ_TAKE take, int64_t ticks,
                              int64_t from, int64_t to) {
    while (from < to) {
        int64_t base = div_floor(from, ticks) * ticks;
        int64_t until = base + ticks < to ? base + ticks : to;
        take.start = (uint32_t)(from - base);
        take.length = (uint32_t)(until - from);
        take_push_rt(rt, &take);
        from = until;
    }
}

// Replace's erases up to tick go to main
static void rec_erase_to_rt(SEQ_TRACK_RT *rt, SEQ_REC *r, int64_t ticks,
                            int64_t tick) {
    int64_t end = r->from + ticks < r->to ? r->from + ticks : r->to;
    if (tick > end)
        tick = end;
    if (!r->replace || r->erased >= tick)
        return;
    SEQ_TAKE take = {.kind = SEQ_TAKE_ERASE,
                     .clip_uid = r->clip_uid,
                     .id_max = r->id_max};
    rec_erase_push_rt(rt, take, ticks, r->erased, tick);
    r->erased = tick;
}

// the note held at pitch ends at tick, its pass's end at the latest; at least
// a tick long
static void rec_note_end_rt(SEQ_TRACK_RT *rt, SEQ_REC *r,
                            const SEQ_COMPILED *clip, int pitch,
                            int64_t tick) {
    SEQ_HELD *held = &r->held[pitch];
    held->on = false;
    r->held_count--;
    int64_t ticks = clip->ticks;
    int64_t base = div_floor(held->from, ticks) * ticks;
    int64_t end = base + ticks;
    if (tick < end)
        end = tick;
    if (end <= held->from)
        end = held->from + 1;
    SEQ_TAKE take = {.kind = SEQ_TAKE_NOTE,
                     .clip_uid = r->clip_uid,
                     .start = (uint32_t)(held->from - base),
                     .length = (uint32_t)(end - held->from),
                     .number = (uint8_t)pitch,
                     .value = held->velocity};
    // an old note not erased yet would cut it
    rec_erase_to_rt(rt, r, ticks, end);
    take_push_rt(rt, &take);
}

// the older points of the controller slot after its last message go up to tick
static void rec_ctl_erase_rt(SEQ_TRACK_RT *rt, const SEQ_REC *r, int slot,
                             int64_t ticks, int64_t tick) {
    SEQ_TAKE take = {.kind = SEQ_TAKE_ERASE_CTL,
                     .clip_uid = r->clip_uid,
                     .number = (uint8_t)slot};
    rec_erase_push_rt(rt, take, ticks, r->moves[slot].at + 1, tick);
}

// the controllers whose move ends by tick stop moving
static void rec_moves_rt(SEQ_TRACK_RT *rt, SEQ_REC *r, int64_t ticks,
                         int64_t tick) {
    for (int s = 0; r->moves_count > 0 && s < SEQ_CTLS; s++) {
        SEQ_MOVE *m = &r->moves[s];
        if (!m->moves)
            continue;
        int64_t end = m->until < r->to ? m->until : r->to;
        if (tick < end)
            continue;
        rec_ctl_erase_rt(rt, r, s, ticks, end);
        m->moves = false;
        r->moves_count--;
    }
}

static void rec_point_push_rt(SEQ_TRACK_RT *rt, const SEQ_REC *r, int slot,
                              float value, int64_t ticks, int64_t tick) {
    SEQ_TAKE take = {.kind = SEQ_TAKE_POINT,
                     .clip_uid = r->clip_uid,
                     .start =
                         (uint32_t)(tick - div_floor(tick, ticks) * ticks),
                     .number = (uint8_t)slot,
                     .value = value};
    take_push_rt(rt, &take);
}

// a message of the controller slot at tick. Moving, it owns the ticks since
// its last one
static void rec_point_rt(SEQ_TRACK_RT *rt, SEQ_REC *r, int slot, float value,
                         int64_t ticks, int64_t tick) {
    SEQ_MOVE *m = &r->moves[slot];
    if (m->moves)
        rec_ctl_erase_rt(rt, r, slot, ticks, tick < m->until ? tick : m->until);
    else
        r->moves_count++;
    // in a short clip the hold must not reach the move's own points
    int64_t hold = ticks / 4 < SEQ_CTL_HOLD ? ticks / 4 : SEQ_CTL_HOLD;
    *m = (SEQ_MOVE){
        .moves = true, .value = value, .at = tick, .until = tick + hold};
    rec_point_push_rt(rt, r, slot, value, ticks, tick);
}

// a controller left off rest goes back where the recording ends, as a held
// note ends there. At the clip's end, where every pass does it, base is r->to
static void rec_rest_rt(SEQ_TRACK_RT *rt, const SEQ_REC *r, int64_t ticks) {
    int64_t base = div_floor(r->to, ticks) * ticks;
    for (int s = 0; s < SEQ_CTLS; s++) {
        const SEQ_MOVE *m = &r->moves[s];
        if (ctl_rules[s] == SEQ_CTL_REST && m->value != 0 && m->at >= base)
            rec_point_push_rt(rt, r, s, 0, ticks, r->to);
    }
}

// what is held ends by the recording's end, the erases reach it, it is over.
// clip NULL: the clip is gone, nothing goes to main
static void rec_finish_rt(SEQ_TRACK_RT *rt, SEQ_REC *r,
                          const SEQ_COMPILED *clip) {
    for (int p = 0; clip && r->held_count > 0 && p <= SEQ_NOTE_MAX; p++)
        if (r->held[p].on)
            rec_note_end_rt(rt, r, clip, p, r->to);
    if (clip) {
        rec_moves_rt(rt, r, clip->ticks, r->to);
        rec_rest_rt(rt, r, clip->ticks);
        rec_erase_to_rt(rt, r, clip->ticks, r->to);
    }
    r->clip_uid = 0;
}

// the recording reaches tick: a held note ends at its pass's end, what moves
// and Replace erase what it passed
static void rec_advance_rt(SEQ_TRACK_RT *rt, SEQ_REC *r,
                           const SEQ_COMPILED *clip, int64_t tick) {
    if (tick > r->to)
        tick = r->to;
    if (tick > r->now) {
        r->now = tick;
        int64_t ticks = clip->ticks;
        for (int p = 0; r->held_count > 0 && p <= SEQ_NOTE_MAX; p++) {
            if (!r->held[p].on)
                continue;
            int64_t end = (div_floor(r->held[p].from, ticks) + 1) * ticks;
            if (end <= tick)
                rec_note_end_rt(rt, r, clip, p, end);
        }
        rec_moves_rt(rt, r, ticks, tick);
        if (tick - r->erased >= SEQ_ERASE_STEP || tick >= r->from + ticks)
            rec_erase_to_rt(rt, r, ticks, tick);
    }
    if (r->now >= r->to)
        rec_finish_rt(rt, r, clip);
}

static SEQ_REC *rec_open_rt(SEQ_TRACK_RT *rt) {
    for (int i = 0; i < SEQ_RECS; i++)
        if (rt->recs[i].clip_uid && rt->recs[i].to == INT64_MAX)
            return &rt->recs[i];
    return NULL;
}

// the open recording ends at beat. It still takes what the player played
// before, as that comes in
static void rec_close_rt(SEQ_TRACK_RT *rt, const SEQ_CYCLE *c, double beat) {
    SEQ_REC *r = rec_open_rt(rt);
    if (!r)
        return;
    r->to = rec_tick(r, c, beat);
}

// a recording of the playing clip from tick from. With no room the ending one
// that ended first finishes now
static void rec_start_rt(SEQ_TRACK_RT *rt, const SEQ_CYCLE *c,
                         const SEQ_PLAN *plan, const SEQ_COMPILED *clip,
                         int64_t from, bool replace) {
    SEQ_REC *r = !rt->recs[0].clip_uid ? &rt->recs[0] : &rt->recs[1];
    if (r->clip_uid) {
        r = rec_end(&rt->recs[0], c) <= rec_end(&rt->recs[1], c) ? &rt->recs[0]
                                                                 : &rt->recs[1];
        rec_finish_rt(rt, r, track_plan_find(plan, r->clip_uid));
    }
    memset(r, 0, sizeof(*r));
    r->clip_uid = rt->clip_uid;
    r->replace = replace;
    r->id_max = clip->id_max;
    r->anchor = rt->anchor;
    r->from = from;
    r->to = INT64_MAX;
    r->now = from;
    r->erased = from;
}

// every recording stops where it got to: a stop or a jump
static void rec_abort_rt(SEQ_TRACK_RT *rt, const SEQ_PLAN *plan) {
    for (int i = 0; i < SEQ_RECS; i++) {
        SEQ_REC *r = &rt->recs[i];
        if (!r->clip_uid)
            continue;
        r->to = r->now;
        rec_finish_rt(rt, r, track_plan_find(plan, r->clip_uid));
    }
}

// whether a Replace recording of the playing clip keeps its event quiet: one
// it erases, of any launch
static bool rec_hides_rt(const SEQ_TRACK_RT *rt, const SEQ_COMPILED *clip,
                         const SEQ_EVENT *ev) {
    int64_t ticks = clip->ticks;
    for (int i = 0; i < SEQ_RECS; i++) {
        const SEQ_REC *r = &rt->recs[i];
        if (r->clip_uid != rt->clip_uid || !r->replace || ev->id > r->id_max)
            continue;
        int64_t at = (int64_t)ev->start - r->from;
        at -= div_floor(at, ticks) * ticks;
        if (r->from + at < r->to)
            return true;
    }
    return false;
}

// whether the player moves the controller slot in a recording of what plays:
// the clip's points of it are quiet
static bool ctl_moves_rt(const SEQ_TRACK_RT *rt, int slot, int64_t tick) {
    for (int i = 0; i < SEQ_RECS; i++) {
        const SEQ_REC *r = &rt->recs[i];
        const SEQ_MOVE *m = &r->moves[slot];
        if (r->clip_uid == rt->clip_uid && r->anchor == rt->anchor &&
            m->moves && tick < m->until && tick < r->to)
            return true;
    }
    return false;
}

// the value ctl has at clip tick at, to send ahead of the events there. false
// for none: a point there sends it, it acts once, a recording keeps it quiet
static bool ctl_value_rt(const SEQ_TRACK_RT *rt, const SEQ_COMPILED *clip,
                         const SEQ_CTL *ctl, uint32_t at, float *out) {
    if (ctl_rules[ctl->slot] == SEQ_CTL_ONCE)
        return false;
    const uint32_t *points = &clip->points[ctl->first];
    uint32_t first = clip->events[points[0]].start;
    if (at < first && ctl_rules[ctl->slot] == SEQ_CTL_REST) {
        *out = 0;
        return true;
    }
    // the last point by at, the first one before it
    uint32_t lo = 0;
    uint32_t hi = at > first ? ctl->count : 1;
    while (hi - lo > 1) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (clip->events[points[mid]].start <= at)
            lo = mid;
        else
            hi = mid;
    }
    const SEQ_EVENT *ev = &clip->events[points[lo]];
    if (ev->start == at || rec_hides_rt(rt, clip, ev))
        return false;
    *out = ev->value;
    return true;
}

// the clip's controllers go to their values at tick, ahead of its events; one
// off rest that has no points any more rests
static void ctls_chase_rt(SEQ_TRACK_RT *rt, const SEQ_CYCLE *c,
                          const SEQ_COMPILED *clip, int64_t tick) {
    int64_t ticks = clip->ticks;
    uint32_t at = (uint32_t)(tick - div_floor(tick, ticks) * ticks);
    NFRAMES_T offset = tick_offset(rt, c, tick);
    bool all = at == 0 || rt->chase == SEQ_CHASE_ALL;
    // a full out sets it again
    rt->chase = SEQ_CHASE_NONE;
    bool has[SEQ_CTLS] = {false};
    for (size_t i = 0; i < clip->ctl_count; i++) {
        int slot = clip->ctls[i].slot;
        has[slot] = true;
        float value;
        if (!ctl_moves_rt(rt, slot, tick) &&
            ctl_value_rt(rt, clip, &clip->ctls[i], at, &value) &&
            (all || value != rt->ctl_sent[slot]))
            ctl_send_rt(rt, c->out, slot, value, offset);
    }
    for (int s = 0; rt->ctl_off_count > 0 && s < SEQ_CTLS; s++)
        if (rt->ctl_off[s] && !has[s])
            ctl_send_rt(rt, c->out, s, 0, offset);
}

// the slot and value of a message a recording takes as a point, -1 for
// another one
static int msg_ctl(const uint8_t *d, float *value) {
    int low = d[1] & 0x7F;
    *value = (float)low;
    switch (midi_type(d)) {
    case MIDI_CC:
        *value = (float)(d[2] & 0x7F);
        return low < SEQ_CCS ? low : -1;
    case MIDI_PITCH_BEND:
        *value = (float)((((d[2] & 0x7F) << 7) | low) + SEQ_BEND_MIN);
        return SEQ_CTL_BEND;
    case MIDI_CHANNEL_PRESSURE:
        return SEQ_CTL_PRESSURE;
    case MIDI_PROGRAM:
        return SEQ_CTL_PROGRAM;
    default:
        return -1;
    }
}

// the cycle's notes and controllers from the in into the recordings, at the
// ticks where the player heard them: the in's latency since the interface and
// the out's until it earlier. A message goes to the recording whose range
// holds its tick: they do not overlap
static void rec_input_rt(SEQ_TRACK_RT *rt, const SEQ_CYCLE *c,
                         const SEQ_PLAN *plan, const MIDI_BUF *in) {
    SEQ_REC *recs = rt->recs;
    if (!recs[0].clip_uid && !recs[1].clip_uid)
        return;
    const TRANSPORT_POS *pos = c->pos;
    double shift = (double)(graph_port_latency_rt(rt->in).max +
                            graph_port_latency_rt(rt->out).max) *
                   pos->beats_per_frame;
    const SEQ_COMPILED *clips[SEQ_RECS];
    for (int i = 0; i < SEQ_RECS; i++)
        clips[i] = track_plan_find(plan, recs[i].clip_uid);
    MIDI_BUF_ITER it = midi_buf_iter(in);
    MIDI_EVENT ev;
    while (midi_buf_next(&it, &ev)) {
        const uint8_t *d = ev.data;
        uint8_t type = midi_type(d);
        float value = 0;
        int slot = -1;
        if (type != MIDI_NOTE_ON && type != MIDI_NOTE_OFF) {
            slot = type < MIDI_SYSEX ? msg_ctl(d, &value) : -1;
            if (slot < 0)
                continue;
        }
        double beat = transport_beat_at(pos, pos->frame + ev.frame) - shift;
        int to = -1;
        int64_t tick = 0;
        for (int i = 0; to < 0 && i < SEQ_RECS; i++) {
            if (!recs[i].clip_uid)
                continue;
            tick = rec_tick(&recs[i], c, beat);
            if (tick >= recs[i].from && tick < recs[i].to)
                to = i;
        }
        if (to < 0)
            continue;
        SEQ_REC *r = &recs[to];
        if (slot >= 0) {
            rec_point_rt(rt, r, slot, value, clips[to]->ticks, tick);
            continue;
        }
        int pitch = d[1] & 0x7F;
        if (r->held[pitch].on)
            rec_note_end_rt(rt, r, clips[to], pitch, tick);
        if (!midi_is_note_on(d))
            continue;
        r->held[pitch] = (SEQ_HELD){.on = true, .velocity = d[2], .from = tick};
        r->held_count++;
    }
    double now =
        transport_beat_at(pos, pos->frame + pos->nframes) - shift;
    for (int i = 0; i < SEQ_RECS; i++)
        if (recs[i].clip_uid)
            rec_advance_rt(rt, &recs[i], clips[i],
                           rec_tick(&recs[i], c, now));
}

// what the echo left on ends at frame 0. false while some is left: out is
// full, the next cycle goes on
static bool echo_end_rt(SEQ_TRACK_RT *rt, MIDI_BUF *out) {
    if (!midi_ctl_held_end(&rt->echo_ctls, out, 0))
        return false;
    for (int p = 0; rt->echo_count > 0 && p <= SEQ_NOTE_MAX; p++) {
        if (!rt->echo_on[p])
            continue;
        uint8_t msg[3] = {(uint8_t)(MIDI_NOTE_OFF | (rt->echo_on[p] - 1)),
                          (uint8_t)p, MIDI_RELEASE_VELOCITY_DEFAULT};
        if (!midi_buf_push(out, 0, msg, 3))
            return false;
        rt->echo_on[p] = 0;
        rt->echo_count--;
    }
    return true;
}

// one message of the in on the track's channel, in the room keep bytes
// leave. A note-off goes to the channel its note-on went out on, one whose
// note-on did not go out is dropped; a pitch sounds once
static bool echo_push_rt(SEQ_TRACK_RT *rt, MIDI_BUF *mix,
                         const MIDI_EVENT *ev, uint8_t channel,
                         uint32_t keep) {
    uint8_t msg[3];
    memcpy(msg, ev->data, ev->size);
    uint8_t type = midi_type(msg);
    msg[0] = (uint8_t)(type | channel);
    if (type == MIDI_NOTE_ON || type == MIDI_NOTE_OFF) {
        int pitch = msg[1] & 0x7F;
        if (rt->echo_on[pitch]) {
            uint8_t off[3] = {
                (uint8_t)(MIDI_NOTE_OFF | (rt->echo_on[pitch] - 1)),
                (uint8_t)pitch, midi_is_note_off(msg) ? msg[2]
                                                      : MIDI_RELEASE_VELOCITY_DEFAULT};
            if (!midi_buf_fits(mix, 3, keep) ||
                !midi_buf_push(mix, ev->frame, off, 3))
                return false;
            rt->echo_on[pitch] = 0;
            rt->echo_count--;
        }
        if (midi_is_note_off(msg))
            return true;
    }
    if (!midi_buf_fits(mix, ev->size, keep) ||
        !midi_buf_push(mix, ev->frame, msg, ev->size))
        return false;
    if (type == MIDI_NOTE_ON) {
        rt->echo_on[msg[1] & 0x7F] = (uint8_t)(channel + 1);
        rt->echo_count++;
    } else {
        midi_ctl_held_msg(&rt->echo_ctls, msg);
    }
    return true;
}

// the in's channel messages on channel merged into out by frame, system
// messages dropped. What out holds always fits (mix holds as much), the
// echo only in the room that leaves
static void echo_rt(SEQ_TRACK_RT *rt, const MIDI_BUF *in, MIDI_BUF *out,
                    uint8_t channel, NFRAMES_T nframes) {
    if (midi_buf_count(in) == 0)
        return;
    MIDI_BUF *mix = rt->mix;
    midi_buf_clear(mix, nframes);
    const MIDI_BUF *srcs[2] = {out, in};
    // what out still has to put in mix
    uint32_t keep = midi_buf_bytes(out);
    MIDI_BUF_MERGE_ITER it = midi_buf_merge_iter(srcs, 2);
    MIDI_EVENT ev;
    uint32_t src = 0;
    while (midi_buf_merge_next(&it, &ev, &src)) {
        uint32_t was = midi_buf_bytes(mix);
        if (src == 0) {
            midi_buf_push(mix, ev.frame, ev.data, ev.size);
            keep -= midi_buf_bytes(mix) - was;
        } else if (midi_type(ev.data) < MIDI_SYSEX &&
                   !echo_push_rt(rt, mix, &ev, channel, keep)) {
            atomic_fetch_add(&rt->echo_lost, 1);
        }
    }
    midi_buf_clear(out, nframes);
    const MIDI_BUF *mixed = mix;
    midi_buf_merge(out, &mixed, 1);
}

// the clip's events at ticks first..last, looping, and the note-offs due by
// last. Its controllers' values go ahead at each pass's start and where a
// chase waits
static void clip_play_rt(SEQ_TRACK_RT *rt, const SEQ_CYCLE *c,
                         const SEQ_COMPILED *clip, int64_t first,
                         int64_t last) {
    int64_t ticks = clip->ticks;
    for (int64_t at = first; at <= last;) {
        int64_t base = div_floor(at, ticks) * ticks;
        if (at == base || rt->chase != SEQ_CHASE_NONE) {
            notes_off_until_rt(rt, c, at);
            ctls_chase_rt(rt, c, clip, at);
        }
        for (size_t i = events_first_at(clip->events, clip->count,
                                        (uint32_t)(at - base));
             i < clip->count && base + clip->events[i].start <= last; i++) {
            const SEQ_EVENT *ev = &clip->events[i];
            int64_t tick = base + ev->start;
            notes_off_until_rt(rt, c, tick);
            int slot = ctl_slot(ev);
            if (rec_hides_rt(rt, clip, ev) ||
                (slot >= 0 && ctl_moves_rt(rt, slot, tick)))
                continue;
            if (slot < 0)
                note_on_rt(rt, c, ev, tick);
            else
                ctl_send_rt(rt, c->out, slot, ev->value,
                            tick_offset(rt, c, tick));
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
    rt->end_pending = !sound_end_rt(rt, c->out, tick_offset(rt, c, to));
    rec_close_rt(rt, c, tick_beat(rt, c, to));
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

// a request that waits for a boundary only while it changes something: a
// launch or recording of a clip the plan has, a Stop while a clip plays, a
// recording of the playing clip while it does not record and the track is
// armed, the end of the open recording
static void request_check_rt(SEQ_TRACK_RT *rt, const SEQ_PLAN *plan,
                             bool armed) {
    SEQ_REQ *req = &rt->queued;
    const SEQ_REC *open = rec_open_rt(rt);
    bool waits = true;
    if (req->kind == SEQ_REQ_LAUNCH || req->kind == SEQ_REQ_RECORD)
        waits = track_plan_find(plan, req->clip_uid) != NULL;
    if (req->kind == SEQ_REQ_STOP)
        waits = rt->clip_uid != 0;
    if (req->kind == SEQ_REQ_RECORD && req->clip_uid == rt->clip_uid)
        waits = armed && !open;
    if (req->kind == SEQ_REQ_RECORD_END)
        waits = open && open->clip_uid == req->clip_uid;
    if (!waits)
        req->kind = SEQ_REQ_NONE;
}

// what the request does at the boundary at. A switch ends what sounds and
// the open recording there and the next clip's tick 0 is there, recording it
// when asked and armed: true. A recording of the playing clip starts there,
// the end of one ends it
static bool request_do_rt(SEQ_TRACK_RT *rt, const SEQ_CYCLE *c,
                          const SEQ_PLAN *plan, double at, bool armed,
                          bool replace) {
    SEQ_REQ req = rt->queued;
    rt->queued.kind = SEQ_REQ_NONE;
    if (req.kind == SEQ_REQ_RECORD_END) {
        rec_close_rt(rt, c, at);
        return false;
    }
    if (req.kind == SEQ_REQ_RECORD && req.clip_uid == rt->clip_uid) {
        rec_start_rt(rt, c, plan, track_plan_find(plan, rt->clip_uid),
                     beat_tick(rt->anchor, c, at), replace);
        return false;
    }
    rt->end_pending =
        !sound_end_rt(rt, c->out, transport_offset_at(c->pos, at));
    rec_close_rt(rt, c, at);
    rt->clip_uid = req.kind == SEQ_REQ_STOP ? 0 : req.clip_uid;
    rt->anchor = at;
    const SEQ_COMPILED *clip = track_plan_find(plan, rt->clip_uid);
    rt->clip_loop = clip && clip->loop;
    rt->pass = 0;
    if (req.kind == SEQ_REQ_RECORD && armed && clip)
        rec_start_rt(rt, c, plan, clip, 0, replace);
    return true;
}

static void track_cycle_rt(SEQ_TRACK_RT *rt, const SEQ_PLAN *plan,
                           MIDI_BUF *out, const MIDI_BUF *in,
                           NFRAMES_T nframes) {
    PRM_CONTAIN *params = rt->params;
    param_msgs_process(params, 1);
    int channel = (int)param_get_value(
                      params, rt->val[SEQ_TRACK_PARAM_CHANNEL], 1) - 1;
    bool mute =
        param_get_value(params, rt->val[SEQ_TRACK_PARAM_MUTE], 1) != 0;
    int quant = (int)param_get_value(params, rt->val[SEQ_TRACK_PARAM_QUANT], 1);
    bool armed =
        param_get_value(params, rt->val[SEQ_TRACK_PARAM_ARM], 1) != 0;
    int monitor =
        (int)param_get_value(params, rt->val[SEQ_TRACK_PARAM_MONITOR], 1);
    bool replace = param_get_value(params, rt->val[SEQ_TRACK_PARAM_REC_MODE],
                                   1) == SEQ_REC_REPLACE;
    bool echo = !mute && (monitor == SEQ_MONITOR_IN ||
                          (monitor == SEQ_MONITOR_AUTO && armed));
    const TRANSPORT_POS *pos = transport_get_rt(rt->transport);
    SEQ_CYCLE c = {.pos = pos,
                   .out = out,
                   .tick_rate = SEQ_TICKS_WHOLE / pos->music.beat_type,
                   .channel = (uint8_t)channel};
    // what a full out kept from ending: nothing started after it in that
    // cycle (out stayed full), so all that sounds goes. The ends from here to
    // the cycle's first event are at most one note-off a pitch and one message
    // a resting controller: they fit
    if (rt->end_pending)
        rt->end_pending = !sound_end_rt(rt, out, 0);
    // the clip's values go out again after what the echo puts to rest
    if (!echo && midi_ctl_held_any(&rt->echo_ctls))
        rt->chase = SEQ_CHASE_ALL;
    // with the ends above, at most two messages a pitch and three controllers
    // a channel: they fit
    if (!echo)
        echo_end_rt(rt, out);
    if (rt->channel != channel) {
        midi_ctl_held_end(&rt->echo_ctls, out, 0);
        ctls_rest_rt(rt, out, 0);
        for (int i = 0; i < SEQ_CTLS; i++)
            rt->ctl_sent[i] = NAN;
        rt->channel = (uint8_t)channel;
        rt->chase = SEQ_CHASE_ALL;
    }

    const SEQ_COMPILED *clip = track_plan_find(plan, rt->clip_uid);
    if (!clip)
        rt->clip_uid = 0;
    // a removed clip's recording takes nothing more
    for (int i = 0; i < SEQ_RECS; i++)
        if (!track_plan_find(plan, rt->recs[i].clip_uid))
            rt->recs[i].clip_uid = 0;
    request_check_rt(rt, plan, armed);
    if (plan && plan->gen != rt->plan_seen) {
        notes_check_rt(rt, clip, out);
        if (!clip)
            ctls_rest_rt(rt, out, 0);
        if (rt->chase == SEQ_CHASE_NONE)
            rt->chase = SEQ_CHASE_CHANGED;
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
    if (!pos->rolling || jumped || mute) {
        sound_end_rt(rt, out, 0);
        rt->chase = SEQ_CHASE_ALL;
    }
    if (!pos->rolling || jumped)
        rec_abort_rt(rt, plan);
    else if (!armed)
        rec_close_rt(rt, &c, pos->grid_from);
    rt->rolling = pos->rolling;
    rt->grid_to = pos->grid_to;
    rt->beat_type = pos->music.beat_type;
    if (pos->rolling) {
        int64_t first = tick_after(rt, &c, pos->grid_from);
        double at = 0;
        if (rt->queued.kind != SEQ_REQ_NONE && boundary_rt(pos, quant, &at)) {
            // up to the boundary, the next clip's or the rest from it
            int64_t until = tick_after(rt, &c, nextafter(at, -INFINITY));
            if (clip)
                clip_run_rt(rt, &c, clip, first, until - 1, mute);
            first = until;
            if (request_do_rt(rt, &c, plan, at, armed, replace))
                first = 0;
            clip = track_plan_find(plan, rt->clip_uid);
        }
        if (clip)
            clip_run_rt(rt, &c, clip, first,
                        tick_after(rt, &c, pos->grid_to) - 1, mute);
        rec_input_rt(rt, &c, plan, in);
    }
    if (echo)
        echo_rt(rt, in, out, (uint8_t)channel, nframes);
    // stopped, grid_to is the beat it stands at
    rt->tick = play_tick_rt(rt, &c, clip, pos->grid_to);
}

// main reads the fields only between two even play_seq values that agree
static void play_publish_rt(SEQ_TRACK_RT *rt) {
    unsigned int seq = atomic_load(&rt->play_seq);
    atomic_store(&rt->play_seq, seq + 1);
    const SEQ_REC *open = rec_open_rt(rt);
    atomic_store(&rt->play_clip, rt->clip_uid);
    atomic_store(&rt->play_tick, rt->tick);
    atomic_store(&rt->play_rec, open ? open->clip_uid : 0);
    if (rt->queued.kind == SEQ_REQ_NONE)
        atomic_store(&rt->play_done, rt->reqs_taken);
    atomic_store(&rt->play_seq, seq + 2);
}

// GRAPH_PROCESS_FN
static bool track_process_rt(void *arg, NFRAMES_T nframes) {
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
    MIDI_BUF *out = graph_port_midi_rt(rt->out);
    if (atomic_load(&rt->halt)) {
        // the edges' delays would hold the note-offs past the last cycle
        graph_port_midi_flush_rt(rt->out);
        bool ended = sound_end_rt(rt, out, 0);
        if (echo_end_rt(rt, out) && ended)
            atomic_store(&rt->halted, true);
        return true;
    }
    track_cycle_rt(rt, plan, out, graph_port_midi_rt(rt->in), nframes);
    play_publish_rt(rt);
    if (rt->clip_uid == 0 && rt->queued.kind == SEQ_REQ_NONE &&
        rt->sounding == 0 && rt->ctl_off_count == 0)
        atomic_store(&rt->idle_at, rt->reqs_taken);
    atomic_store(&rt->echo_held, rt->echo_count > 0 ||
                                     midi_ctl_held_any(&rt->echo_ctls));
    // a halt set while the cycle ran may have read the old echo_held
    if (atomic_load(&rt->halt))
        echo_end_rt(rt, out);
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

static int track_request(SEQ_TRACK *track, SEQ_REQ req) {
    if (ring_buffer_write(track->rt->reqs, &req, sizeof(req)) != 1)
        return -1;
    track->rt->reqs_sent++;
    track->rt->req_last = req;
    return 0;
}

// the takes waiting in the queue into pending. false when pending could not
// grow: the rest waits in the queue
static bool takes_drain(SEQ_TRACK_RT *rt) {
    for (;;) {
        if (rt->pending_count == rt->pending_cap) {
            size_t cap = rt->pending_cap ? rt->pending_cap * 2 : SEQ_TAKES;
            SEQ_TAKE *grown = realloc(rt->pending, sizeof(SEQ_TAKE) * cap);
            if (!grown)
                return false;
            rt->pending = grown;
            rt->pending_cap = cap;
        }
        if (ring_buffer_read(rt->takes, &rt->pending[rt->pending_count],
                             sizeof(SEQ_TAKE)) != 1)
            return true;
        rt->pending_count++;
    }
}

static bool take_erases(const SEQ_TAKE *take, const SEQ_EVENT *ev) {
    return take->kind == SEQ_TAKE_ERASE ? ev->id <= take->id_max
                                        : ctl_slot(ev) == take->number;
}

// a later take erases the recorded point takes[at]
static bool point_erased(const SEQ_TAKE *takes, size_t count, size_t at) {
    const SEQ_TAKE *point = &takes[at];
    for (size_t t = at + 1; t < count; t++) {
        const SEQ_TAKE *take = &takes[t];
        if (take->kind == SEQ_TAKE_ERASE_CTL &&
            take->clip_uid == point->clip_uid &&
            take->number == point->number && point->start >= take->start &&
            point->start - take->start < take->length)
            return true;
    }
    return false;
}

// the ids of the clip's events the erasing takes name, into ids when it is not
// NULL. Returns how many, one counted as often as it is named
static size_t takes_erased(const SEQ_CLIP *clip, const SEQ_TAKE *takes,
                           size_t count, uint32_t *ids) {
    size_t n = 0;
    for (size_t t = 0; t < count; t++) {
        const SEQ_TAKE *take = &takes[t];
        if (take->clip_uid != clip->item.uid ||
            (take->kind != SEQ_TAKE_ERASE && take->kind != SEQ_TAKE_ERASE_CTL))
            continue;
        uint64_t to = (uint64_t)take->start + take->length;
        for (size_t i = events_first_at(clip->events, clip->event_count,
                                        take->start);
             i < clip->event_count && clip->events[i].start < to; i++) {
            const SEQ_EVENT *ev = &clip->events[i];
            if (!take_erases(take, ev))
                continue;
            if (ids)
                ids[n] = ev->id;
            n++;
        }
    }
    return n;
}

// the pending takes of the clip with uid as one edit: what was recorded in,
// what the recording erased out. Done takes get clip_uid 0, also those of a
// clip that is gone. -1 when an allocation failed, they stay
static int takes_apply(SEQUENCER *seq, SEQ_TRACK_RT *rt, uint32_t uid) {
    int clip_id = store_find_uid(&seq->clips, uid);
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    SEQ_EDIT *edits = NULL;
    uint32_t *ids = NULL;
    int ret = -1;
    if (clip) {
        size_t taken = 0;
        for (size_t t = 0; t < rt->pending_count; t++)
            taken += rt->pending[t].clip_uid == uid &&
                     (rt->pending[t].kind == SEQ_TAKE_NOTE ||
                      rt->pending[t].kind == SEQ_TAKE_POINT);
        size_t erased =
            takes_erased(clip, rt->pending, rt->pending_count, NULL);
        ids = malloc(sizeof(uint32_t) * (erased + 1));
        edits = malloc(sizeof(SEQ_EDIT) * (erased + taken + 1));
        if (!ids || !edits)
            goto done;
        takes_erased(clip, rt->pending, rt->pending_count, ids);
        qsort(ids, erased, sizeof(uint32_t), id_cmp);
        size_t n = 0;
        for (size_t i = 0; i < erased; i++)
            if (i == 0 || ids[i] != ids[i - 1])
                edits[n++] = (SEQ_EDIT){.op = SEQ_EDIT_REMOVE,
                                        .event = {.id = ids[i]}};
        for (size_t t = 0; t < rt->pending_count; t++) {
            const SEQ_TAKE *take = &rt->pending[t];
            if (take->clip_uid != uid)
                continue;
            if (take->kind == SEQ_TAKE_POINT &&
                !point_erased(rt->pending, rt->pending_count, t))
                edits[n++] = (SEQ_EDIT){
                    .op = SEQ_EDIT_INSERT,
                    .event = ctl_point(take->number, take->start, take->value)};
            if (take->kind == SEQ_TAKE_NOTE)
                edits[n++] = (SEQ_EDIT){.op = SEQ_EDIT_INSERT,
                                        .event = {.start = take->start,
                                                  .length = take->length,
                                                  .kind = SEQ_EVENT_NOTE,
                                                  .number = take->number,
                                                  .value = take->value}};
        }
        if (seq_events_edit(seq, clip_id, edits, n, true) ==
            SEQ_EVENTS_ERR_ALLOC)
            goto done;
    }
    ret = 0;
    for (size_t t = 0; t < rt->pending_count; t++)
        if (rt->pending[t].clip_uid == uid)
            rt->pending[t].clip_uid = 0;
done:
    free(ids);
    free(edits);
    return ret;
}

// what the track recorded into its clips. An allocation that fails leaves
// the rest for the next call
static int track_takes(SEQUENCER *seq, SEQ_TRACK *track) {
    SEQ_TRACK_RT *rt = track->rt;
    int ret = takes_drain(rt) ? 0 : -1;
    for (size_t t = 0; t < rt->pending_count; t++) {
        if (rt->pending[t].clip_uid == 0)
            continue;
        if (takes_apply(seq, rt, rt->pending[t].clip_uid) != 0) {
            ret = -1;
            break;
        }
    }
    size_t kept = 0;
    for (size_t t = 0; t < rt->pending_count; t++)
        if (rt->pending[t].clip_uid != 0)
            rt->pending[kept++] = rt->pending[t];
    rt->pending_count = kept;
    return ret;
}

// compiles the clips whose events or length changed and hands each track's
// process its clips. -1 when an allocation failed
static int clips_publish(SEQUENCER *seq) {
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

int seq_update(SEQUENCER *seq) {
    if (!seq)
        return -1;
    int ret = 0;
    for (unsigned int i = 0; i < seq->tracks.count; i++)
        if (track_takes(seq, (SEQ_TRACK *)store_ordered(&seq->tracks, i)) !=
            0)
            ret = -1;
    if (clips_publish(seq) != 0)
        ret = -1;
    return ret;
}

// the request once the clip is in its track's plan
static int clip_request(SEQUENCER *seq, int clip_id, SEQ_REQ req) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    if (!clip)
        return -1;
    SEQ_TRACK *track = clip_track(seq, clip);
    // the takes wait for seq_update
    clips_publish(seq);
    // [main-thread] publishes the plans
    if (!track_plan_find(atomic_load(&track->rt->plan), clip->item.uid))
        return -1;
    req.clip_uid = clip->item.uid;
    return track_request(track, req);
}

int seq_clip_launch(SEQUENCER *seq, int clip_id) {
    return clip_request(seq, clip_id, (SEQ_REQ){.kind = SEQ_REQ_LAUNCH});
}

int seq_clip_record(SEQUENCER *seq, int clip_id) {
    return clip_request(seq, clip_id, (SEQ_REQ){.kind = SEQ_REQ_RECORD});
}

int seq_clip_record_end(SEQUENCER *seq, int clip_id) {
    SEQ_CLIP *clip = clip_get(seq, clip_id);
    if (!clip)
        return -1;
    return track_request(clip_track(seq, clip),
                         (SEQ_REQ){.kind = SEQ_REQ_RECORD_END,
                                   .clip_uid = clip->item.uid});
}

int seq_track_stop(SEQUENCER *seq, int track_id) {
    SEQ_TRACK *track = track_get(seq, track_id);
    return track ? track_request(track, (SEQ_REQ){.kind = SEQ_REQ_STOP}) : -1;
}

void seq_events_watch(SEQUENCER *seq, SEQ_EDITED_FN fn, void *arg) {
    if (!seq)
        return;
    seq->edited = fn;
    seq->edited_arg = arg;
}

bool seq_recording(SEQUENCER *seq) {
    if (!seq)
        return false;
    for (unsigned int i = 0; i < seq->tracks.count; i++) {
        SEQ_TRACK_RT *rt = ((SEQ_TRACK *)store_ordered(&seq->tracks, i))->rt;
        SEQ_PLAY play = track_play(rt);
        if (play.rec_uid != 0 || (play.done != rt->reqs_sent &&
                                  rt->req_last.kind == SEQ_REQ_RECORD))
            return true;
    }
    return false;
}

void seq_drops_take(SEQUENCER *seq, SEQ_DROPS_FN fn, void *arg) {
    if (!seq || !fn)
        return;
    for (unsigned int i = 0; i < seq->tracks.count; i++) {
        SEQ_TRACK_RT *rt = ((SEQ_TRACK *)store_ordered(&seq->tracks, i))->rt;
        uint32_t takes = atomic_exchange(&rt->takes_lost, 0);
        uint32_t echoed = atomic_exchange(&rt->echo_lost, 0);
        if (takes || echoed)
            fn(arg, seq->tracks.order[i], takes, echoed);
    }
}
