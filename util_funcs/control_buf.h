#pragma once
#include "../structs.h"
#include <stdbool.h>
#include <stdint.h>

// A time-ordered buffer of param records for one cycle, one per control port.
// ONLY new/free/dropped_take on [main-thread] others in a thread
// ([audio-thread]) that fills the buffers

// max sources control_buf_merge takes
#define CONTROL_BUF_MERGE_MAX 16

typedef enum {
    CONTROL_SET = 0, // its source plays value in place of the param's own
    CONTROL_OFFSET,  // its source adds value to what the param plays
    CONTROL_RELEASE, // its source stops playing the param, value is not used
} ControlKind;

typedef struct _control_rec {
    uint32_t frame;
    uint32_t param; // its uid, unique program-wide
    PARAM_T value;
    ControlKind kind;
    // what plays the param: its uid is unique within its tag, as a graph
    // node's owner. A release ends only what the same source plays
    uint32_t source_tag;
    uint32_t source_uid;
} CONTROL_REC;

typedef struct _control_buf CONTROL_BUF;

typedef struct _control_buf_iter {
    const CONTROL_BUF *buf;
    uint32_t idx;
} CONTROL_BUF_ITER;

typedef struct _control_buf_merge_iter {
    uint32_t n;
    CONTROL_BUF_ITER its[CONTROL_BUF_MERGE_MAX];
} CONTROL_BUF_MERGE_ITER;

// capacity in records
// [main-thread]
CONTROL_BUF *control_buf_new(uint32_t capacity);
// [main-thread]
void control_buf_free(CONTROL_BUF *buf);

// empty it for a cycle of nframes, before the cycle's first push
void control_buf_clear(CONTROL_BUF *buf, uint32_t nframes);
// false when dropped: the buffer is full, frame >= nframes, an unknown kind, or
// a set or offset whose value is not finite. A frame earlier than the last
// pushed one is moved up to it, so the order holds and no release is lost. Same
// frame keeps the push order
bool control_buf_push(CONTROL_BUF *buf, CONTROL_REC rec);

uint32_t control_buf_count(const CONTROL_BUF *buf);
// records it still has room for
uint32_t control_buf_room(const CONTROL_BUF *buf);

CONTROL_BUF_ITER control_buf_iter(const CONTROL_BUF *buf);
// next record in frame order, false at the end
bool control_buf_next(CONTROL_BUF_ITER *it, CONTROL_REC *rec);

// walks the first CONTROL_BUF_MERGE_MAX of srcs together, ordered by frame.
// Same frame: the lower index in srcs first. NULL ones are empty
CONTROL_BUF_MERGE_ITER control_buf_merge_iter(const CONTROL_BUF *const *srcs,
                                              uint32_t n);
// next record and its index in srcs, false at the end
bool control_buf_merge_next(CONTROL_BUF_MERGE_ITER *it, CONTROL_REC *rec,
                            uint32_t *src);

// pushes the records of srcs to dst in that order, after what dst holds - clear
// it first. dst must not be one of srcs. Those past CONTROL_BUF_MERGE_MAX count
// as dropped
void control_buf_merge(CONTROL_BUF *dst, const CONTROL_BUF *const *srcs,
                       uint32_t n);

// records dropped since the last call
// [main-thread]
uint32_t control_buf_dropped_take(CONTROL_BUF *buf);
