#pragma once
#include <stdint.h>

// Sequencer events contract shared by the data layer (app_data.c) and the
// context layer (app_intrf.c). Dependency-free, included by data_object.h
// since DataOps references these types.
//
// A clip's events are not contexts: DATA_CAP_SEQ_EVENTS reads a tick range
// (seq_query) and changes a batch (seq_edit). An edit that changed them
// arrives as CX_CHANGED on the clip, so a view re-queries what it shows then.
// Events sort by start, then id. After every edit a NOTE ends at the start of
// the next NOTE of its pitch; of two at one start only the newer is kept, so
// at most 128 NOTEs overlap a tick. A controller has one point at a tick, the
// newer one.
// DATA_CAP_PLAYHEAD is read every frame - no event says it moved, nor that
// the clip's length or meter changed.

// event ticks per quarter note
#define DATA_SEQ_PPQ 1920

// all but NOTE are points of the track's channel's controllers: each holds its
// value until the controller's next one
typedef enum {
    DATA_SEQ_NOTE = 0,
    DATA_SEQ_CC,
    DATA_SEQ_PITCH_BEND,
    DATA_SEQ_PRESSURE,
    DATA_SEQ_PROGRAM,
} DataSeqKind;

// a kind filter is a mask of these
#define DATA_SEQ_KIND_BIT(kind) (1u << (kind))
#define DATA_SEQ_KINDS_ALL 0xffffffffu
// a number filter that lets every number through
#define DATA_SEQ_NUMBER_ANY 0xffffffffu

// a CC point's numbers are below it, the rest are channel mode messages
#define DATA_SEQ_CCS 120

// lanes a view can lay events out in (tracker columns)
#define DATA_SEQ_LANES 128

// one event, start and length in ticks. id: unique program-wide, never
// reused, 0 = none. NOTE: number = pitch 0-127, value = velocity 1-127,
// length = duration of at least 1. lane: the lane a view prefers to show it
// in, 0 to DATA_SEQ_LANES - 1 - stored, never played.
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
} DataSeqEvent;

typedef enum {
    DATA_SEQ_EDIT_INSERT = 0,
    DATA_SEQ_EDIT_REMOVE,
    DATA_SEQ_EDIT_SET,
} DataSeqEditOp;

// INSERT: a new event, its id ignored and written back. REMOVE: the event
// with event.id. SET: event replaces every field of the one with its id
typedef struct {
    DataSeqEditOp op;
    DataSeqEvent event;
} DataSeqEdit;

// DataSeqPlayhead.flags. PLAYING and QUEUED: it starts again at the next
// boundary. STOPPING: a Stop ends it there. RECORDING: its track records
// into it; REC_QUEUED: from the next boundary, REC_STOPPING: until it
#define DATA_SEQ_PLAYING (1u << 0)
#define DATA_SEQ_QUEUED (1u << 1)
#define DATA_SEQ_STOPPING (1u << 2)
#define DATA_SEQ_RECORDING (1u << 3)
#define DATA_SEQ_REC_QUEUED (1u << 4)
#define DATA_SEQ_REC_STOPPING (1u << 5)

typedef struct {
    // the clip tick while PLAYING, else 0
    uint32_t tick;
    uint32_t flags;
    // the clip's length, a bar and a beat of its meter, in ticks
    uint32_t length;
    uint32_t bar;
    uint32_t beat;
} DataSeqPlayhead;
