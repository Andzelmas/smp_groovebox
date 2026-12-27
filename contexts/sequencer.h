#pragma once
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include "../engine/graph.h"
#include "../engine/transport.h"
#include "params.h"

// The sequencer's tracks and their clips. Each kind is a flat store of
// structs that never move while they live: a new one takes the slot a removed
// one left, its place in the kind's order is the add's. A clip belongs to the
// track whose uid it holds. uids are unique program-wide, a removed one's
// comes back only when an add is given it. Knows no backend. Every function
// here is [main-thread]; a track node's process reads only what seq_update
// hands it, the track's params and the transport.
// A track plays one clip at a time from its anchor beat while the transport
// rolls, on the track's channel: looping, or once when the clip's Loop is off -
// at its length the track stops itself. Loop turned off while it plays: the
// pass under way is the last.
// Where playback enters a clip - a launch, a new pass, a locate, an unmute -
// and where an edit changed them, its controllers' values at that tick go out
// first. The sustain pedal, pitch bend and pressure rest before their first
// point, and again once the clip stops; another controller has its first
// point's value there and keeps its last one.
// An armed track records what its MIDI in plays into the clip it plays, notes
// and controllers at the ticks where the player heard them: shifted back by
// the in's latency since the audio interface and the out's until it. A
// recorded controller replaces its older points from each message on until a
// beat after the last. Monitor echoes the in to the out on the track's Channel

typedef struct _sequencer SEQUENCER;

// a track node's MIDI ports
#define SEQ_TRACK_OUT_NAME "midi_out"
#define SEQ_TRACK_IN_NAME "midi_in"

// the Quant param's values
typedef enum {
    SEQ_QUANT_BAR = 0,
    SEQ_QUANT_BEAT,
    SEQ_QUANT_OFF,
} SeqQuant;

// the Monitor param's values: when the in is echoed. AUTO: while armed
typedef enum {
    SEQ_MONITOR_OFF = 0,
    SEQ_MONITOR_AUTO,
    SEQ_MONITOR_IN,
} SeqMonitor;

// the Rec_Mode param's values. REPLACE: the first clip length a recording
// passes loses the events it had there
typedef enum {
    SEQ_REC_OVERDUB = 0,
    SEQ_REC_REPLACE,
} SeqRecMode;

// event ticks per quarter note, and per whole note: a beat of a meter's den
// is SEQ_TICKS_WHOLE / den ticks
#define SEQ_PPQ 1920
#define SEQ_TICKS_WHOLE (4 * SEQ_PPQ)

// all but NOTE are points of the channel's controllers
typedef enum {
    SEQ_EVENT_NOTE = 0,
    SEQ_EVENT_CC,
    SEQ_EVENT_PITCH_BEND,
    SEQ_EVENT_PRESSURE,
    SEQ_EVENT_PROGRAM,
    SEQ_EVENT_KIND_COUNT
} SeqEventKind;

// a kind filter is a mask of these
#define SEQ_KIND_BIT(kind) (1u << (kind))
#define SEQ_KINDS_ALL ((1u << SEQ_EVENT_KIND_COUNT) - 1)
// a number filter that lets every number through
#define SEQ_NUMBER_ANY UINT32_MAX

// a CC point's numbers are below it, the rest are channel mode messages
#define SEQ_CCS 120

// lanes an event can prefer
#define SEQ_LANES 128

// one event of a clip, start and length in ticks. id: unique program-wide,
// never reused, 0 = none. NOTE: number = pitch 0-127, value = velocity 1-127,
// length = duration of at least 1. lane: the lane a view prefers to show it
// in, below SEQ_LANES - kept, never played.
// A point has length and lane 0. CC: number = the CC, value 0-127.
// PITCH_BEND: value -8192 to 8191, 0 = centre. PRESSURE (the channel's) and
// PROGRAM: value 0-127. These three have number 0. Every value is whole
typedef struct {
    uint32_t id;
    uint32_t start;
    uint32_t length;
    uint16_t kind;
    uint16_t number;
    float value;
    uint16_t lane;
} SEQ_EVENT;

typedef enum {
    SEQ_EDIT_INSERT = 0,
    SEQ_EDIT_REMOVE,
    SEQ_EDIT_SET,
} SeqEditOp;

// INSERT: a new event, written back with its id - a new one for id 0, else
// its own: one handed out before that the clip does not have. REMOVE: the
// event with event.id. SET: event replaces every field of the one with its id
typedef struct {
    SeqEditOp op;
    SEQ_EVENT event;
} SEQ_EDIT;

// an event a change touched, as it was before: absent when the change added
// it (was.id is its id either way)
typedef struct {
    SEQ_EVENT was;
    bool absent;
} SEQ_TOUCHED;

typedef enum {
    SEQ_EVENTS_OK = 0,
    // no clip, or a kind, CC number or op not accepted
    SEQ_EVENTS_ERR_INVALID = -1,
    // an id the clip does not have, or this call removed; an INSERT's id not
    // handed out yet, the clip's or another INSERT's
    SEQ_EVENTS_ERR_ID = -2,
    // a failed allocation, or the event ids ran out
    SEQ_EVENTS_ERR_ALLOC = -3,
} SeqEventsResult;

// walks a query's matches, see seq_events_iter_init. Fields are private
typedef struct {
    const SEQ_EVENT *events;
    size_t count;
    size_t at;
    uint32_t from;
    uint32_t to;
    uint32_t kinds;
    uint32_t number;
} SEQ_EVENTS_ITER;

// seq_clip_play_state's flags. PLAYING and QUEUED: it starts again at the
// next boundary. STOPPING: a Stop ends it there. REC_QUEUED: its recording
// starts at the next boundary, REC_STOPPING: ends there
#define SEQ_CLIP_PLAYING (1u << 0)
#define SEQ_CLIP_QUEUED (1u << 1)
#define SEQ_CLIP_STOPPING (1u << 2)
#define SEQ_CLIP_RECORDING (1u << 3)
#define SEQ_CLIP_REC_QUEUED (1u << 4)
#define SEQ_CLIP_REC_STOPPING (1u << 5)

// what a track lost since the last seq_drops_take: recorded events (or a
// recording's erases) the queue to main had no room for, echoed messages the
// out had none for
typedef void (*SEQ_DROPS_FN)(void *arg, int track_id, uint32_t takes,
                             uint32_t echoed);

// the clip's events changed - it holds the change already. touched: every
// event the change touched, sorted by id
typedef void (*SEQ_EDITED_FN)(void *arg, int clip_id,
                              const SEQ_TOUCHED *touched, size_t count);

// a track's node goes on graph, owned by (track_tag, the track's uid), and
// follows transport. NULL on failure
SEQUENCER *seq_init(GRAPH *graph, TRANSPORT *transport, uint64_t track_tag);
// before the process halts (quit): every track's sounding notes end at once
// and its controllers rest, past what its edges' delays hold; then the tracks
// send nothing more. Waits until a cycle pushed them, at most a second
void seq_halt(SEQUENCER *seq);
// every track goes, with its clips and node
void seq_clean(SEQUENCER *seq);

// was a track or a clip added or removed since the last call. Check-and-clear
bool seq_changed(SEQUENCER *seq);

// adds what the tracks recorded to their clips, compiles the clips whose
// events or length changed and hands each track's process its clips as they
// are now; frees what no process reads any more. Call regularly. -1 when an
// allocation failed - what was handed over stays, the next call retries
int seq_update(SEQUENCER *seq);
// fn gets each track that lost something since the last call
void seq_drops_take(SEQUENCER *seq, SEQ_DROPS_FN fn, void *arg);
// fn gets every change of a clip's events: edits, recording's takes; NULL
// for none
void seq_events_watch(SEQUENCER *seq, SEQ_EDITED_FN fn, void *arg);
// a track records, or has a recording queued
bool seq_recording(SEQUENCER *seq);

// an add's place past the last
#define SEQ_PLACE_END UINT_MAX

// a new track at place in the order, "Track_N" for N = num, or the lowest N
// no track has when num is 0 or taken, with its node, a MIDI out and a MIDI
// in. uid: 0 for a new one, else one handed out before that no track has.
// Its params: Channel, Mute, Quant, Arm, Monitor, Rec_Mode. Returns its uid,
// 0 on failure
uint32_t seq_track_add(SEQUENCER *seq, uint32_t uid, uint32_t num,
                       unsigned int place);
// the track, its clips and its node with the node's edges - the graph ends
// the notes they left sounding. -1 on error
int seq_track_remove(SEQUENCER *seq, int track_id);
// queues a stop for the track's process; it replaces a launch or stop the
// process has not acted on. Once the transport rolls, it ends the clip at the
// next boundary of the track's Quant. -1 on error or a full queue
int seq_track_stop(SEQUENCER *seq, int track_id);
// the tracks in the order they were added: how many, and the track_id of the
// idx-th (-1 past the end)
unsigned int seq_track_count(SEQUENCER *seq);
int seq_track_at(SEQUENCER *seq, unsigned int idx);
// every track_id is below it, an empty slot's included
unsigned int seq_track_slots(SEQUENCER *seq);
// its Arm param's ui value
bool seq_track_armed(SEQUENCER *seq, int track_id);
// -1 when no track has it
int seq_track_find_uid(SEQUENCER *seq, uint32_t uid);
// 0 / NULL for an empty slot or on error. The name is the track's, valid
// while it lives
uint32_t seq_track_uid(SEQUENCER *seq, int track_id);
// the N of its name
uint32_t seq_track_num(SEQUENCER *seq, int track_id);
const char *seq_track_name(SEQUENCER *seq, int track_id);
// "" gives back "Track_N". -1, the name kept, on error or for a name
// str_name_valid refuses: at most 31 bytes
int seq_track_rename(SEQUENCER *seq, int track_id, const char *name);
// the name came from a rename, it is not the default
bool seq_track_named(SEQUENCER *seq, int track_id);
PRM_CONTAIN *seq_track_params(SEQUENCER *seq, int track_id);
// opaque handle, valid while the track lives. NULL for an empty slot
void *seq_track_handle(SEQUENCER *seq, int track_id);
// false (out-params untouched) for a NULL handle
bool seq_track_resolve(void *handle, SEQUENCER **out_seq, int *out_track_id);

// a new empty clip at place among the track's, uid and "Clip_N" as for a
// track among the track's clips. Its params: Length in bars of its meter,
// Meter_Num, Meter_Den, Loop (on). Returns its uid, 0 on failure
uint32_t seq_clip_add(SEQUENCER *seq, int track_id, uint32_t uid, uint32_t num,
                      unsigned int place);
// a copy of the clip at the end of its track's: its name if it was renamed
// (else named as seq_clip_add names a new one), its params' values and its
// events with new ids. Returns its uid, 0 on failure
uint32_t seq_clip_duplicate(SEQUENCER *seq, int clip_id);
// -1 on error
int seq_clip_remove(SEQUENCER *seq, int clip_id);
// queues the clip's launch for its track's process, as seq_track_stop: the
// boundary becomes the clip's anchor, its tick 0. Hands the processes their
// clips first as seq_update does, the takes aside, so the process has the
// clip. -1 also when it could not be handed over
int seq_clip_launch(SEQUENCER *seq, int clip_id);
// queues the clip's recording, as seq_clip_launch: at the boundary a clip
// that does not play starts there recording, the playing one records from
// there on. The track records only while armed; a disarm ends it at once, a
// Stop, a launch or another clip's recording at their boundary
int seq_clip_record(SEQUENCER *seq, int clip_id);
// queues the end of the clip's recording at the next boundary, it plays on.
// Replaces a recording of it that waits
int seq_clip_record_end(SEQUENCER *seq, int clip_id);
// the track's clips in order, as seq_track_count / seq_track_at
unsigned int seq_clip_count(SEQUENCER *seq, int track_id);
int seq_clip_at(SEQUENCER *seq, int track_id, unsigned int idx);
// the rest as for tracks
unsigned int seq_clip_slots(SEQUENCER *seq);
int seq_clip_find_uid(SEQUENCER *seq, uint32_t uid);
uint32_t seq_clip_uid(SEQUENCER *seq, int clip_id);
// the uid of the clip's track
uint32_t seq_clip_track_uid(SEQUENCER *seq, int clip_id);
uint32_t seq_clip_num(SEQUENCER *seq, int clip_id);
const char *seq_clip_name(SEQUENCER *seq, int clip_id);
int seq_clip_rename(SEQUENCER *seq, int clip_id, const char *name);
bool seq_clip_named(SEQUENCER *seq, int clip_id);
PRM_CONTAIN *seq_clip_params(SEQUENCER *seq, int clip_id);
void *seq_clip_handle(SEQUENCER *seq, int clip_id);
bool seq_clip_resolve(void *handle, SEQUENCER **out_seq, int *out_clip_id);
// the clip's length in ticks, from its params as they are now. Events past
// it are kept. 0 on error
uint32_t seq_clip_ticks(SEQUENCER *seq, int clip_id);
// the ticks of a bar and of a beat of the clip's meter. false (outs
// untouched) on error
bool seq_clip_meter(SEQUENCER *seq, int clip_id, uint32_t *out_bar,
                    uint32_t *out_beat);
// SEQ_CLIP_* as of the process's last cycle and the requests since,
// *out_tick the clip tick that cycle reached while it plays (0 otherwise, and
// for a one-shot waiting for its start). 0 on error
uint32_t seq_clip_play_state(SEQUENCER *seq, int clip_id, uint32_t *out_tick);

// A clip's events, sorted by start then id. After every edit a NOTE ends at
// the start of the next NOTE of its pitch, and of two at one start only the
// newer is kept, as of two points of one controller.
// it walks the events overlapping [from, to) whose kind is in kinds and number
// is number (or any), in order - a length 0 counts as 1 tick. Valid until the
// clip's next edit or removal. Yields nothing for no clip or an empty range
void seq_events_iter_init(SEQUENCER *seq, int clip_id, uint32_t from,
                          uint32_t to, uint32_t kinds, uint32_t number,
                          SEQ_EVENTS_ITER *it);
// the next match, NULL past the last
const SEQ_EVENT *seq_events_iter_next(SEQ_EVENTS_ITER *it);
// writes up to cap of the iterator's matches. Returns how many match, however
// many were written. out may be NULL for cap 0. 0 on error
size_t seq_events_query(SEQUENCER *seq, int clip_id, uint32_t from,
                        uint32_t to, uint32_t kinds, uint32_t number,
                        SEQ_EVENT *out, size_t cap);
// applies the edits in order, all or none. REMOVE and SET name events the
// clip had before the call. A CC number past SEQ_CCS is refused, the other
// fields are clamped to their kind's ranges, a value rounded. clamp_to_clip:
// an INSERT's start and length to the clip's ticks, a SET's only where it
// changes them; without it they stay past the end. Either way start + length
// stays within 32 bits, a kept length cut to fit. SEQ_EVENTS_OK gives each
// INSERT of id 0 its new id; on an error nothing changed
SeqEventsResult seq_events_edit(SEQUENCER *seq, int clip_id, SEQ_EDIT *edits,
                                size_t count, bool clamp_to_clip);
// moves when an edit changed the clip's events. 0 on error, as for a new clip
uint32_t seq_events_generation(SEQUENCER *seq, int clip_id);
// did the generation move since the last call. Check-and-clear
bool seq_events_changed(SEQUENCER *seq, int clip_id);

// Edits of every NOTE of a clip, those past its end too, as one batch of
// seq_events_edit: all or none, lanes kept, the edit's rules applied after.
// SEQ_EVENTS_ERR_INVALID for no clip or an argument out of range

// each start to the nearest step, a tie to the later one, of steps a beat of
// the clip's meter; the beat must split into whole steps. A note inside the
// clip that lands on its end goes to 0. Lengths kept
SeqEventsResult seq_events_quantize(SEQUENCER *seq, int clip_id,
                                    uint32_t steps);
// pitches up by semitones (down when negative), limited so that all stay in
// 0-127
SeqEventsResult seq_events_transpose(SEQUENCER *seq, int clip_id,
                                     int32_t semitones);
// velocities times percent / 100, rounded, kept in 1-127. percent is finite
// and not negative
SeqEventsResult seq_events_velocity_scale(SEQUENCER *seq, int clip_id,
                                          double percent);
// removes every event, whatever its kind
SeqEventsResult seq_events_clear(SEQUENCER *seq, int clip_id);
