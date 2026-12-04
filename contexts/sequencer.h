#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "../engine/graph.h"
#include "params.h"

// The sequencer's tracks and their clips. Each kind is a flat store of
// structs that never move while they live: a new one takes the slot a removed
// one left, yet comes last in the kind's order. A clip belongs to the track
// whose uid it holds. uids are unique program-wide and never reused. Knows no
// backend. Every function here is [main-thread]

typedef struct _sequencer SEQUENCER;

// a track node's MIDI output
#define SEQ_TRACK_PORT_NAME "midi_out"

// the Quant param's values
typedef enum {
    SEQ_QUANT_BAR = 0,
    SEQ_QUANT_BEAT,
    SEQ_QUANT_OFF,
} SeqQuant;

// event ticks per quarter note, and per whole note: a beat of a meter's den
// is SEQ_TICKS_WHOLE / den ticks
#define SEQ_PPQ 1920
#define SEQ_TICKS_WHOLE (4 * SEQ_PPQ)

typedef enum {
    SEQ_EVENT_NOTE = 0,
    SEQ_EVENT_KIND_COUNT
} SeqEventKind;

// a kind filter is a mask of these
#define SEQ_KIND_BIT(kind) (1u << (kind))
#define SEQ_KINDS_ALL ((1u << SEQ_EVENT_KIND_COUNT) - 1)

// one event of a clip, start and length in ticks. id: unique program-wide,
// never reused, 0 = none. NOTE: number = pitch 0-127, value = velocity 1-127,
// length = duration of at least 1
typedef struct {
    uint32_t id;
    uint32_t start;
    uint32_t length;
    uint16_t kind;
    uint16_t number;
    int32_t value;
} SEQ_EVENT;

typedef enum {
    SEQ_EDIT_INSERT = 0,
    SEQ_EDIT_REMOVE,
    SEQ_EDIT_SET,
} SeqEditOp;

// INSERT: a new event, its id ignored and written back. REMOVE: the event
// with event.id. SET: event replaces every field of the one with its id
typedef struct {
    SeqEditOp op;
    SEQ_EVENT event;
} SEQ_EDIT;

// a track's node goes on graph, owned by (track_tag, the track's uid). NULL
// on failure
SEQUENCER *seq_init(GRAPH *graph, uint64_t track_tag);
// every track goes, with its clips and node
void seq_clean(SEQUENCER *seq);

// was a track or a clip added or removed since the last call. Check-and-clear
bool seq_changed(SEQUENCER *seq);

// a new track at the end, "Track_N" for the lowest N no track has, with its
// node and a MIDI out. Its params: Channel, Mute, Quant. Returns its uid, 0
// on failure
uint32_t seq_track_add(SEQUENCER *seq);
// the track, its clips and its node with the node's edges. -1 on error
int seq_track_remove(SEQUENCER *seq, int track_id);
// the tracks in the order they were added: how many, and the track_id of the
// idx-th (-1 past the end)
unsigned int seq_track_count(SEQUENCER *seq);
int seq_track_at(SEQUENCER *seq, unsigned int idx);
// every track_id is below it, an empty slot's included
unsigned int seq_track_slots(SEQUENCER *seq);
// -1 when no track has it
int seq_track_find_uid(SEQUENCER *seq, uint32_t uid);
// 0 / NULL for an empty slot or on error. The name is the track's, valid
// while it lives
uint32_t seq_track_uid(SEQUENCER *seq, int track_id);
const char *seq_track_name(SEQUENCER *seq, int track_id);
PRM_CONTAIN *seq_track_params(SEQUENCER *seq, int track_id);
// opaque handle, valid while the track lives. NULL for an empty slot
void *seq_track_handle(SEQUENCER *seq, int track_id);
// false (out-params untouched) for a NULL handle
bool seq_track_resolve(void *handle, SEQUENCER **out_seq, int *out_track_id);

// a new empty clip at the end of the track's, "Clip_N" for the lowest N none
// of the track's clips has. Its params: Length in bars of its meter,
// Meter_Num, Meter_Den. Returns its uid, 0 on failure
uint32_t seq_clip_add(SEQUENCER *seq, int track_id);
// -1 on error
int seq_clip_remove(SEQUENCER *seq, int clip_id);
// the track's clips in order, as seq_track_count / seq_track_at
unsigned int seq_clip_count(SEQUENCER *seq, int track_id);
int seq_clip_at(SEQUENCER *seq, int track_id, unsigned int idx);
// the rest as for tracks
unsigned int seq_clip_slots(SEQUENCER *seq);
int seq_clip_find_uid(SEQUENCER *seq, uint32_t uid);
uint32_t seq_clip_uid(SEQUENCER *seq, int clip_id);
// the uid of the clip's track
uint32_t seq_clip_track_uid(SEQUENCER *seq, int clip_id);
const char *seq_clip_name(SEQUENCER *seq, int clip_id);
PRM_CONTAIN *seq_clip_params(SEQUENCER *seq, int clip_id);
void *seq_clip_handle(SEQUENCER *seq, int clip_id);
bool seq_clip_resolve(void *handle, SEQUENCER **out_seq, int *out_clip_id);
// the clip's length in ticks, from its params as they are now. Events past
// it are kept. 0 on error
uint32_t seq_clip_ticks(SEQUENCER *seq, int clip_id);

// A clip's events, sorted by start then id. After every edit a NOTE ends at
// the start of the next NOTE of its pitch, and of two at one start only the
// newer is kept.
// writes up to cap of the events overlapping [from, to) whose kind is in
// kinds, in order - a length 0 counts as 1 tick. Returns how many match,
// however many were written. out may be NULL for cap 0. 0 on error
size_t seq_events_query(SEQUENCER *seq, int clip_id, uint32_t from,
                        uint32_t to, uint32_t kinds, SEQ_EVENT *out,
                        size_t cap);
// applies the edits in order, all or none. REMOVE and SET name events the
// clip had before the call. Only NOTE is accepted. Pitch and velocity are
// clamped to their ranges; an INSERT's start and length to the clip's ticks,
// a SET's only where it changes them. Returns 0, each INSERT's event.id set.
// -1, nothing changed: an id the clip does not have (or this call removed),
// a kind or op not accepted, or a failed allocation
int seq_events_edit(SEQUENCER *seq, int clip_id, SEQ_EDIT *edits,
                    size_t count);
// moves when an edit changed the clip's events. 0 on error, as for a new clip
uint32_t seq_events_generation(SEQUENCER *seq, int clip_id);
